#include "compiler_embed_internal.h"

typedef struct {
    n00bb_embed_graph_t *graph;
    const n00bb_abi_type_components_t *components;
    const n00bb_abi_type_identity_rows_t *types;
    const n00bb_abi_type_layout_rows_t *layouts;
    ir_module_t *runtime;
} embed_walk_t;

static uint64_t
unit_at(const uint8_t *at, uint32_t bits)
{
    switch (bits) {
    case 8: return *at;
    case 16: return (uint64_t)at[0] | (uint64_t)at[1] << 8;
    case 32: return read32(at);
    case 64: return read64(at);
    default: return 0;
    }
}

static const n00b_abi_type_v1 *
type_row(embed_walk_t *walk, uint32_t index)
{
    return index && index < walk->types->count ? &walk->types->rows[index]
                                               : nullptr;
}

static const n00b_abi_trace_v1 *
trace_row(embed_walk_t *walk, uint32_t index)
{
    return index && index < walk->layouts->trace_count
        ? &walk->layouts->traces[index] : nullptr;
}

static int64_t
component_at(embed_walk_t *walk, n00b_abi_range_v1 range, uint32_t at)
{
    if (at >= range.count || range.first < walk->components->stream_base)
        return -1;
    size_t index = range.first - walk->components->stream_base + at;
    return index < walk->components->count
        ? walk->components->indexes[index] : -1;
}

static int64_t
layout_at(embed_walk_t *walk, n00b_abi_range_v1 range, uint32_t at)
{
    if (at >= range.count || range.first < walk->layouts->stream_base)
        return -1;
    size_t index = range.first - walk->layouts->stream_base + at;
    return index < walk->layouts->stream_index_count
        ? walk->layouts->stream_indexes[index] : -1;
}

static size_t
type_bytes(const n00b_abi_type_v1 *row)
{
    return row && row->size_bits <= (uint64_t)(SIZE_MAX - 7) * 8
        ? (size_t)((row->size_bits + 7) / 8) : SIZE_MAX;
}

static size_t
type_stride(const n00b_abi_type_v1 *row)
{
    size_t bytes = type_bytes(row);
    uint32_t alignment = row ? row->alignment_bytes : 0;
    if (!alignment || bytes == SIZE_MAX
        || bytes > SIZE_MAX - (alignment - 1)) return 0;
    return (bytes + alignment - 1) / alignment * alignment;
}

static bool
fits(embed_walk_t *walk, size_t source, uint64_t offset, size_t bytes)
{
    n00bb_embed_node_t *node = &walk->graph->nodes.data[source];
    return offset <= node->size && bytes <= node->size - (size_t)offset;
}

static uint32_t
find_type(const n00bb_abi_type_identity_rows_t *types, uint64_t typehash)
{
    for (size_t i = 1; types && i < types->count; i++)
        if (types->rows[i].typehash == typehash) return (uint32_t)i;
    return 0;
}

static uint32_t
logical_type(embed_walk_t *walk, n00bb_embed_parsed_t *parsed,
             uint32_t stream, uint64_t *typehash)
{
    if (!stream) return 0;
    for (size_t i = 0; i < parsed->logical.len; i++) {
        n00bb_embed_logical_t *entry = &parsed->logical.data[i];
        if (entry->stream_type != stream) continue;
        if (!entry->runtime_type)
            entry->runtime_type = find_type(walk->types, entry->typehash);
        if (entry->runtime_type && typehash) *typehash = entry->typehash;
        return entry->runtime_type;
    }
    return 0;
}

static bool
add_edge(embed_walk_t *walk, size_t source, uint64_t source_offset,
         size_t target, uint64_t target_offset)
{
    return core_list_try_push(walk->graph->edges, ((n00bb_embed_edge_t){
        .source = source, .source_offset = source_offset,
        .target = target, .target_offset = target_offset}));
}

static bool
visit_pointer(embed_walk_t *walk, size_t source, uint64_t offset)
{
    if (!fits(walk, source, offset, 8)) return false;
    n00bb_embed_node_t *from = &walk->graph->nodes.data[source];
    uint64_t wire = read64(from->bytes + offset);
    if (!wire) return true;
    if ((uint32_t)(wire >> 32) != from->parsed->base_address) return false;
    uint32_t target_offset = (uint32_t)wire;
    for (size_t i = from->parsed->node_start; i < walk->graph->nodes.len; i++) {
        n00bb_embed_node_t *target = &walk->graph->nodes.data[i];
        if (target->parsed != from->parsed) break;
        if (target_offset < target->wire_offset) continue;
        uint64_t interior = (uint64_t)target_offset - target->wire_offset;
        if (interior < target->size || (!target->size && !interior))
            return add_edge(walk, source, offset, i, interior);
    }
    return false;
}

static bool
add_type_slot(embed_walk_t *walk, size_t source, uint64_t offset,
              uint32_t stream, uint32_t kind, uint32_t *runtime_type)
{
    if (!fits(walk, source, offset, 4)) return false;
    uint64_t hash = 0;
    uint32_t local = logical_type(walk, walk->graph->nodes.data[source].parsed,
        stream, &hash);
    if (!local || !core_list_try_push(walk->graph->slots,
            ((n00bb_embed_slot_t){.node = source, .offset = offset,
                .table = N00B_ABI_TABLE_TYPE, .kind = kind,
                .typehash = hash}))) return false;
    if (runtime_type) *runtime_type = local;
    return true;
}

static bool visit_value(embed_walk_t *walk, size_t source, uint64_t offset,
                        uint32_t type_index);

static bool
visit_children(embed_walk_t *walk, size_t source, uint64_t offset,
               n00b_abi_range_v1 children)
{
    for (uint32_t i = 0; i < children.count; i++) {
        int64_t index = layout_at(walk, children, i);
        if (index <= 0 || (size_t)index >= walk->layouts->trace_child_count)
            return false;
        const n00b_abi_trace_child_v1 *child =
            &walk->layouts->trace_children[index];
        const n00b_abi_type_v1 *row = type_row(walk, child->child_type_index);
        if (!row || row->kind == N00B_ABI_TYPE_FOREIGN) return false;
        uint64_t count = child->repeat_count ? child->repeat_count : 1;
        uint64_t stride = child->stride_bits / 8;
        if (child->stride_bits & 7 || (count > 1 && !stride)) return false;
        for (uint64_t r = 0; r < count; r++) {
            if (r && stride > (UINT64_MAX - child->byte_offset) / r)
                return false;
            uint64_t at = child->byte_offset + r * stride;
            if (at > UINT64_MAX - offset
                || !visit_value(walk, source, offset + at,
                    child->child_type_index)) return false;
        }
    }
    return true;
}

static bool
visit_arm(embed_walk_t *walk, size_t source, uint64_t offset,
          const n00b_abi_trace_v1 *trace, bool unset_is_empty)
{
    if (!trace->tag_extractor_index
        || trace->tag_extractor_index >= walk->layouts->tag_extractor_count)
        return false;
    const n00b_abi_tag_extractor_v1 *tag =
        &walk->layouts->tag_extractors[trace->tag_extractor_index];
    if (tag->unit_byte_offset > UINT64_MAX - offset
        || !fits(walk, source, offset + tag->unit_byte_offset,
            tag->unit_width_bits / 8)) return false;
    uint64_t active = (unit_at(walk->graph->nodes.data[source].bytes
            + offset + tag->unit_byte_offset, tag->unit_width_bits)
        & tag->mask) >> tag->lsb_position;
    if (unset_is_empty && !active) return true;
    for (uint32_t i = 0; i < trace->arms.count; i++) {
        int64_t index = layout_at(walk, trace->arms, i);
        if (index <= 0 || (size_t)index >= walk->layouts->trace_arm_count)
            return false;
        const n00b_abi_trace_arm_v1 *arm = &walk->layouts->trace_arms[index];
        if (arm->tag_value == active)
            return visit_children(walk, source, offset, arm->children);
    }
    return true;
}

static bool
option_set(embed_walk_t *walk, size_t source, uint64_t offset,
           const n00b_abi_trace_v1 *trace, uint32_t type_index)
{
    if (!trace->tag_extractor_index
        || trace->tag_extractor_index >= walk->layouts->tag_extractor_count)
        return false;
    const n00b_abi_tag_extractor_v1 *tag =
        &walk->layouts->tag_extractors[trace->tag_extractor_index];
    n00bb_embed_node_t *node = &walk->graph->nodes.data[source];
    if (!fits(walk, source, offset + tag->unit_byte_offset,
            tag->unit_width_bits / 8)) return false;
    const uint8_t *unit = node->bytes + offset + tag->unit_byte_offset;
    if (tag->kind == N00B_ABI_TAG_DIRECT_BITS)
        return (unit_at(unit, tag->unit_width_bits) & tag->mask) != 0;
    if (tag->kind == N00B_ABI_TAG_POINTER_NULL)
        return read64(unit) != 0;
    if (read64(node->bytes + offset)) return true;
    uint64_t depth = 0;
    for (uint32_t current = type_index;;) {
        const n00b_abi_type_v1 *row = type_row(walk, current);
        if (!row || row->kind != N00B_ABI_TYPE_OPTION) break;
        depth++;
        int64_t child = component_at(walk, row->components, 0);
        if (child <= 0) break;
        current = (uint32_t)child;
    }
    uint64_t code = unit_at(unit, tag->unit_width_bits);
    return depth && code < depth - 1;
}

static uint32_t
flat_element(embed_walk_t *walk, uint32_t type_index, uint32_t flat_rank)
{
    uint32_t current = type_index;
    for (uint32_t level = 0; level < flat_rank; level++) {
        const n00b_abi_type_v1 *row = type_row(walk, current);
        int64_t component = row && row->kind == N00B_ABI_TYPE_ARRAY
            ? component_at(walk, row->components, 0) : -1;
        if (component <= 0) return 0;
        current = (uint32_t)component;
    }
    return current;
}

static bool
visit_array_backing(embed_walk_t *walk, size_t source)
{
    n00bb_embed_node_t *node = &walk->graph->nodes.data[source];
    if (node->size < 24) return false;
    const uint8_t *shape = node->bytes;
    uint64_t total = read64(shape);
    uint32_t rank = read32(shape + 8);
    uint32_t flat = read32(shape + 12);
    if (!rank || !flat || flat > rank) return false;
    if (rank > (node->size - 24) / 8) return false;
    size_t descriptor = 24 + (size_t)rank * 8;
    if (descriptor > node->size) return false;
    uint32_t element_index = flat_element(walk, node->type_index, flat);
    const n00b_abi_type_v1 *element = type_row(walk, element_index);
    if (!element || !element->alignment_bytes) return false;
    uint64_t mask = element->alignment_bytes - 1;
    uint64_t data_mask = mask > 7 ? mask : 7;
    if (descriptor > UINT64_MAX - data_mask) return false;
    uint64_t data_offset = (descriptor + data_mask) & ~data_mask;
    if (data_offset > node->size) return false;
    uint64_t packed = element->flags & N00B_ABI_TYPE_FLAG_BITS
        ? element->semantic_width_bits
        : element->flags & N00B_ABI_TYPE_FLAG_BOOL ? 1 : 0;
    if (packed) {
        if (total && packed > (UINT64_MAX - 7) / total) return false;
        uint64_t bytes = (total * packed + 7) / 8;
        return bytes <= node->size - (size_t)data_offset;
    }
    size_t stride = type_stride(element);
    if (!stride || total > (node->size - (size_t)data_offset) / stride)
        return false;
    for (uint64_t i = 0; i < total; i++)
        if (!visit_value(walk, source, data_offset + i * stride,
                element_index)) return false;
    return true;
}

static bool
visit_box(embed_walk_t *walk, size_t source, uint64_t offset)
{
    if (!fits(walk, source, offset, 16)) return false;
    const uint8_t *box = walk->graph->nodes.data[source].bytes + offset;
    uint32_t field = read32(box + 4);
    uint32_t stream = field & 0x7fffffffu;
    if (!stream) return true;
    uint32_t item_index = 0;
    if (!add_type_slot(walk, source, offset + 4, stream,
            N00B_ABI_PATCH_BOX_TYPE, &item_index)) return false;
    const n00b_abi_type_v1 *item = type_row(walk, item_index);
    if (!item) return false;
    return item->size_bits > 64 ? visit_pointer(walk, source, offset + 8)
        : visit_value(walk, source, offset + 8, item_index);
}

static bool
visit_value(embed_walk_t *walk, size_t source, uint64_t offset,
            uint32_t type_index)
{
    const n00b_abi_type_v1 *row = type_row(walk, type_index);
    size_t bytes = type_bytes(row);
    if (!row || bytes == SIZE_MAX || !fits(walk, source, offset, bytes)
        || row->kind == N00B_ABI_TYPE_FOREIGN
        || row->kind == N00B_ABI_TYPE_VIEW) return false;
    if (row->flags & N00B_ABI_TYPE_FLAG_TYPE_INDEX) {
        uint32_t stream = (uint32_t)unit_at(
            walk->graph->nodes.data[source].bytes + offset, 32);
        return add_type_slot(walk, source, offset, stream,
            N00B_ABI_PATCH_INDEX, nullptr);
    }
    bool unary = row->kind == N00B_ABI_TYPE_OPTION
        || row->kind == N00B_ABI_TYPE_WRAPPER
        || row->kind == N00B_ABI_TYPE_ATOMIC;
    if (unary && !row->tracing_index) {
        int64_t child = component_at(walk, row->components, 0);
        const n00b_abi_type_v1 *inner = child > 0
            ? type_row(walk, (uint32_t)child) : nullptr;
        if (!inner) return false;
        if (row->kind == N00B_ABI_TYPE_OPTION
            && (inner->kind == N00B_ABI_TYPE_REFERENCE
                || inner->kind == N00B_ABI_TYPE_OBJECT)
            && !read64(walk->graph->nodes.data[source].bytes + offset))
            return true;
        return visit_value(walk, source, offset, (uint32_t)child);
    }
    if (!row->tracing_index || row->kind == N00B_ABI_TYPE_PRIMITIVE)
        return true;
    if (row->kind == N00B_ABI_TYPE_REFERENCE && row->size_bits == 128) {
        uint32_t stream = read32(walk->graph->nodes.data[source].bytes
            + offset + 8);
        return add_type_slot(walk, source, offset + 8, stream,
                   N00B_ABI_PATCH_INDEX, nullptr)
            && visit_pointer(walk, source, offset);
    }
    switch (row->kind) {
    case N00B_ABI_TYPE_ARRAY: {
        if (!fits(walk, source, offset, 16)) return false;
        const uint8_t *value = walk->graph->nodes.data[source].bytes + offset;
        bool data = read64(value) != 0;
        bool descriptor = read64(value + 8) != 0;
        if (data != descriptor) return false;
        return visit_pointer(walk, source, offset)
            && visit_pointer(walk, source, offset + 8);
    }
    case N00B_ABI_TYPE_STRING: {
        if (!fits(walk, source, offset, 16)) return false;
        const uint8_t *value = walk->graph->nodes.data[source].bytes + offset;
        uint64_t tag = read64(value + 8) >> N00B_ABI_STRING_TAG_SHIFT;
        if (!tag || !read64(value)) return true;
        return visit_pointer(walk, source, offset);
    }
    case N00B_ABI_TYPE_REFERENCE:
    case N00B_ABI_TYPE_OBJECT:
        return visit_pointer(walk, source, offset);
    case N00B_ABI_TYPE_BOX:
    case N00B_ABI_TYPE_UNION:
        return visit_box(walk, source, offset);
    case N00B_ABI_TYPE_CALLBACK: {
        if (!fits(walk, source, offset, 16)) return false;
        const uint8_t *callback = walk->graph->nodes.data[source].bytes + offset;
        if (read32(callback)) return false;
        return add_type_slot(walk, source, offset + 4, read32(callback + 4),
                   N00B_ABI_PATCH_INDEX, nullptr)
            && visit_pointer(walk, source, offset + 8);
    }
    default:
        break;
    }
    const n00b_abi_trace_v1 *trace = trace_row(walk, row->tracing_index);
    if (!trace) return false;
    switch (row->kind) {
    case N00B_ABI_TYPE_RECORD:
    case N00B_ABI_TYPE_TUPLE:
        return visit_children(walk, source, offset, trace->fixed_children)
            && (!trace->tag_extractor_index
                || visit_arm(walk, source, offset, trace, false));
    case N00B_ABI_TYPE_VARIANT:
        return visit_arm(walk, source, offset, trace, true);
    case N00B_ABI_TYPE_OPTION:
    case N00B_ABI_TYPE_WRAPPER:
    case N00B_ABI_TYPE_ATOMIC: {
        if (row->kind == N00B_ABI_TYPE_OPTION
            && !option_set(walk, source, offset, trace, type_index))
            return true;
        int64_t child = component_at(walk, row->components, 0);
        return child > 0 && visit_value(walk, source, offset,
            (uint32_t)child);
    }
    case N00B_ABI_TYPE_ENUM:
    case N00B_ABI_TYPE_FLAGSET:
    case N00B_ABI_TYPE_NIL:
        return true;
    default:
        return false;
    }
}

static bool
visit_node(embed_walk_t *walk, size_t source)
{
    n00bb_embed_node_t *node = &walk->graph->nodes.data[source];
    if (node->flags & N00B_ABI_BAKED_NODE_ARRAY_BACKING)
        return visit_array_backing(walk, source);
    const n00b_abi_type_v1 *row = type_row(walk, node->type_index);
    if (!row) return false;
    size_t stride = type_stride(row);
    if (!stride) return node->size == 0
        && visit_value(walk, source, 0, node->type_index);
    if (!node->size || node->size % stride) return false;
    size_t count = node->size / stride;
    for (size_t i = 0; i < count; i++)
        if (!visit_value(walk, source, i * stride, node->type_index))
            return false;
    return true;
}

bool
n00bb_embed_prepare_walk(n00bb_embed_graph_t *graph,
    const n00bb_abi_type_components_t *components,
    const n00bb_abi_type_identity_rows_t *types,
    const n00bb_abi_type_layout_rows_t *layouts, ir_module_t *runtime)
{
    embed_walk_t walk = {
        .graph = graph, .components = components, .types = types,
        .layouts = layouts, .runtime = runtime,
    };
    for (size_t i = 0; i < graph->nodes.len; i++) {
        n00bb_embed_node_t *node = &graph->nodes.data[i];
        if (!node->typehash) continue;
        node->type_index = find_type(types, node->typehash);
        if (!node->type_index) {
            graph->failed = node->parsed->input;
            return false;
        }
        const n00b_abi_type_v1 *row = type_row(&walk, node->type_index);
        node->alignment = row->alignment_bytes;
        if (node->flags & N00B_ABI_BAKED_NODE_ARRAY_BACKING
            && node->alignment < 8) node->alignment = 8;
        if (!node->alignment) {
            graph->failed = node->parsed->input;
            return false;
        }
    }
    for (size_t i = 0; i < graph->state->embed_inputs.len; i++) {
        n00bb_embed_parsed_t *parsed = graph->state->embed_inputs.data[i].graph;
        if (!parsed) {
            graph->failed = &graph->state->embed_inputs.data[i];
            return false;
        }
        if (parsed->prepared) continue;
        if (parsed->input->raw) {
            parsed->prepared = true;
            continue;
        }
        for (size_t n = parsed->node_start; n < graph->nodes.len; n++) {
            n00bb_embed_node_t *node = &graph->nodes.data[n];
            if (node->parsed != parsed) break;
            if (!visit_node(&walk, n)) {
                graph->failed = parsed->input;
                return false;
            }
        }
        parsed->prepared = true;
    }
    return true;
}
