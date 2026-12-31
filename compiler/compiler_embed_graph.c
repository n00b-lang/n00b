#include "compiler_embed_internal.h"
#include "diagnostics.h"

#define EMBED_MAGIC 0xee1cbab01ac0cac1ull
#define EMBED_MARKER 0xffffffffffffffffull
#define EMBED_PROFILE 0xe91cbab0u
#define EMBED_TYPES 0xea1cbab0u
#define EMBED_SYNC 0xee1cbab0u
#define EMBED_STOP 0xe51cbab0u

static void
write32(uint8_t *at, uint32_t value)
{
    for (size_t i = 0; i < 4; i++) at[i] = (uint8_t)(value >> (8 * i));
}

static void
write64(uint8_t *at, uint64_t value)
{
    write32(at, (uint32_t)value);
    write32(at + 4, (uint32_t)(value >> 32));
}

static bool
extent(size_t at, size_t bytes, size_t length)
{
    return at <= length && bytes <= length - at;
}

static bool
add_node(n00bb_embed_graph_t *graph, n00bb_embed_parsed_t *parsed,
         const uint8_t *bytes, uint8_t *owned, size_t size,
         uint32_t alignment, uint64_t typehash, uint32_t flags,
         uint32_t wire_offset, size_t *index)
{
    if (!core_list_try_push(graph->nodes, ((n00bb_embed_node_t){
            .bytes = bytes, .owned = owned, .size = size,
            .alignment = alignment ? alignment : 1, .typehash = typehash,
            .flags = flags, .wire_offset = wire_offset, .parsed = parsed})))
        return false;
    if (index) *index = graph->nodes.len - 1;
    return true;
}

static bool
add_edge(n00bb_embed_graph_t *graph, size_t source, uint64_t source_offset,
         size_t target, uint64_t target_offset)
{
    return core_list_try_push(graph->edges, ((n00bb_embed_edge_t){
        .source = source, .source_offset = source_offset,
        .target = target, .target_offset = target_offset}));
}

static uint64_t
expected_hash(n00bb_tu_state_t *state, n00bb_embed_input_t *input)
{
    return input->expected
        ? th_hash(state->types, th_resolve(input->expected)) : 0;
}

static void
report_invalid(n00bb_embed_graph_t *graph, n00bb_embed_input_t *input)
{
    if (!input || input->diagnosed) return;
    input->diagnosed = true;
    n00bb_report(core_translation_unit_diagnostics(graph->unit), graph->unit,
        N00B_DIAG_EMBED_INVALID, link_source_location(input->node),
        N00B_TEXT_EMBED_INVALID_STREAM, N00BB_ARGS(ARG_TEXT(input->path)));
}

static bool
build_raw(n00bb_embed_graph_t *graph, n00bb_embed_input_t *input)
{
    n00bb_embed_parsed_t *parsed = core_alloc(n00bb_embed_parsed_t);
    memset(parsed, 0, sizeof(*parsed));
    parsed->input = input;
    parsed->node_start = graph->nodes.len;
    input->graph = parsed;
    uint64_t hash = expected_hash(graph->state, input);
    if (!hash) return false;
    uint8_t *root = core_alloc_array(uint8_t, 16);
    memset(root, 0, 16);
    const ir_final_layout_t *layout = ir_layout_final_visible(
        graph->state->ir_module, input->expected,
        ir_module_target(graph->state->ir_module));
    if (!add_node(graph, parsed, root, root, 16,
            layout ? layout->alignment_bytes : 1, hash, 0, 0,
            &parsed->root)) return false;
    if (!input->size) return true;
    uint8_t *descriptor = core_alloc_array(uint8_t, 32);
    memset(descriptor, 0, 32);
    write64(descriptor, input->size);
    write32(descriptor + 8, 1);
    write32(descriptor + 12, 1);
    write64(descriptor + 24, input->size);
    size_t shape = 0, data = 0;
    return add_node(graph, parsed, descriptor, descriptor, 32, 8, 0,
               N00B_ABI_BAKED_NODE_IMMUTABLE, 0, &shape)
        && add_node(graph, parsed, input->bytes, nullptr, input->size, 1, 0,
               N00B_ABI_BAKED_NODE_IMMUTABLE, 0, &data)
        && add_edge(graph, parsed->root, 0, data, 0)
        && add_edge(graph, parsed->root, 8, shape, 0);
}

static bool
parse_types(n00bb_embed_parsed_t *parsed,
            const uint8_t *record, size_t bytes, uint32_t *total)
{
    if (bytes < 24) return false;
    uint32_t count = read32(record + 16);
    if (read32(record + 20) != 0) return false;
    size_t unaligned = 24 + (size_t)count * 16;
    size_t expected = (unaligned + 15) & ~(size_t)15;
    if (expected != bytes || *total > UINT32_MAX - count) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *entry = record + 24 + (size_t)i * 16;
        uint32_t stream = read32(entry);
        uint32_t runtime = read32(entry + 4);
        uint64_t hash = read64(entry + 8);
        if (!stream || runtime || !hash || hash == EMBED_MARKER) return false;
        for (size_t j = 0; j < parsed->logical.len; j++)
            if (parsed->logical.data[j].stream_type == stream
                || parsed->logical.data[j].typehash == hash) return false;
        if (!core_list_try_push(parsed->logical, ((n00bb_embed_logical_t){
                .stream_type = stream, .typehash = hash}))) return false;
    }
    *total += count;
    return true;
}

static bool
parse_marshal(n00bb_embed_graph_t *graph, n00bb_embed_input_t *input)
{
    n00bb_embed_parsed_t *parsed = core_alloc(n00bb_embed_parsed_t);
    memset(parsed, 0, sizeof(*parsed));
    parsed->input = input;
    parsed->node_start = graph->nodes.len;
    parsed->logical = core_list_new(n00bb_embed_logical_t);
    input->graph = parsed;
    if (input->size < 32 || input->size > UINT32_MAX + 32ull
        || read64(input->bytes) != EMBED_MAGIC
        || read32(input->bytes + 8) != 1
        || read32(input->bytes + 20) != 32
        || read64(input->bytes + 24) != 0) return false;
    parsed->base_address = read32(input->bytes + 12);
    uint32_t root_offset = read32(input->bytes + 16);
    if (!parsed->base_address) return false;
    const uint8_t *body = input->bytes + 32;
    size_t length = input->size - 32;
    size_t cursor = 0;
    uint32_t allocations = 0, types = 0, roots = 0;
    bool profile = false, batch = false, stopped = false;
    uint64_t wanted = expected_hash(graph->state, input);
    if (!wanted) return false;
    while (cursor < length) {
        if (!extent(cursor, 16, length)) return false;
        const uint8_t *record = body + cursor;
        uint64_t first = read64(record);
        if (first != EMBED_MARKER) {
            if (!profile || stopped || (batch == false && roots != 0)
                || !first || first == EMBED_MARKER) return false;
            uint64_t meta = read64(record + 8);
            if ((meta & 0xf5) != 0) return false;
            uint64_t payload = meta >> 8;
            if (payload > SIZE_MAX - 16) return false;
            size_t unaligned = 16 + (size_t)payload;
            if (unaligned > SIZE_MAX - 15) return false;
            size_t bytes = (unaligned + 15) & ~(size_t)15;
            if (!bytes || !extent(cursor, bytes, length)) return false;
            for (size_t i = unaligned; i < bytes; i++)
                if (record[i] != 0) return false;
            if (!allocations) {
                if (cursor + 16 != root_offset || first != wanted) return false;
            }
            if (allocations == UINT32_MAX
                || !add_node(graph, parsed, record + 16, nullptr,
                    (size_t)payload, 1, first,
                    (uint32_t)(meta & 0xff), (uint32_t)(cursor + 16),
                    nullptr)) return false;
            if (!allocations) parsed->root = graph->nodes.len - 1;
            allocations++;
            batch = true;
            cursor += bytes;
            continue;
        }
        uint32_t op = read32(record + 8);
        uint32_t bytes = read32(record + 12);
        if (bytes < 16 || (bytes & 15) || !extent(cursor, bytes, length))
            return false;
        if (op == EMBED_PROFILE) {
            if (profile || cursor != 0 || bytes != 64
                || read32(record + 16) != 1 || read32(record + 20) != 1
                || read64(record + 24) != 1 || read32(record + 32) != 1
                || read32(record + 36) != 1 || read32(record + 40) != 16
                || read32(record + 44) != 1 || (read32(record + 48) & ~1u)
                || !(read32(record + 48) & 1u) || read32(record + 52)
                || read64(record + 56)) return false;
            profile = true;
        }
        else if (op == EMBED_TYPES) {
            if (!profile || stopped
                || !parse_types(parsed, record, bytes, &types))
                return false;
        }
        else if (op == EMBED_SYNC) {
            if (!profile || stopped || !batch || bytes != 16
                || roots == UINT32_MAX) return false;
            batch = false;
            roots++;
            if (roots != 1) return false;
        }
        else if (op == EMBED_STOP) {
            if (!profile || stopped || batch || bytes != 32
                || cursor + bytes != length
                || read32(record + 16) != allocations
                || read32(record + 20) != types
                || read32(record + 24) != roots || read32(record + 28))
                return false;
            stopped = true;
            cursor += bytes;
            break;
        }
        else return false;
        cursor += bytes;
    }
    return profile && stopped && !batch && cursor == length && roots == 1
        && allocations != 0 && types != 0 && graph->nodes.len > parsed->node_start;
}

static bool
embed_root(void *context, core_string_t identifier, size_t *index)
{
    n00bb_embed_graph_t *graph = context;
    for (size_t i = 0; i < graph->state->embed_inputs.len; i++) {
        n00bb_embed_input_t *input = &graph->state->embed_inputs.data[i];
        n00bb_embed_parsed_t *parsed = input->graph;
        if (parsed && core_string_eq(identifier, input->identifier)) {
            *index = parsed->root;
            return true;
        }
    }
    return graph->legacy && graph->legacy->root(graph->legacy->context,
        identifier, index) && (*index += graph->legacy_node_base, true);
}

static bool
embed_node(void *context, size_t index, const uint8_t **bytes, size_t *size,
           uint32_t *alignment, uint64_t *typehash)
{
    n00bb_embed_graph_t *graph = context;
    if (index < graph->nodes.len) {
        n00bb_embed_node_t *node = &graph->nodes.data[index];
        *bytes = node->bytes;
        *size = node->size;
        *alignment = node->alignment;
        *typehash = node->typehash;
        return true;
    }
    return graph->legacy && graph->legacy->node(graph->legacy->context,
        index - graph->legacy_node_base, bytes, size, alignment, typehash);
}

static bool
embed_edge(void *context, size_t index, size_t *source, size_t *source_offset,
           size_t *target, size_t *target_offset)
{
    n00bb_embed_graph_t *graph = context;
    if (index < graph->edges.len) {
        n00bb_embed_edge_t *edge = &graph->edges.data[index];
        *source = edge->source;
        *source_offset = edge->source_offset;
        *target = edge->target;
        *target_offset = edge->target_offset;
        return true;
    }
    return graph->legacy && graph->legacy->edge(graph->legacy->context,
        index - graph->edges.len, source, source_offset, target,
        target_offset)
        && (*source += graph->legacy_node_base,
            *target += graph->legacy_node_base, true);
}

static uint32_t
embed_flags(void *context, size_t index)
{
    n00bb_embed_graph_t *graph = context;
    return index < graph->nodes.len ? graph->nodes.data[index].flags
        : graph->legacy ? graph->legacy->flags(graph->legacy->context,
            index - graph->legacy_node_base) : 0;
}

static th_type *
embed_type(void *context, uint64_t typehash)
{
    n00bb_embed_graph_t *graph = context;
    return n00bb_known_type_for_hash(graph->analysis, typehash);
}

static bool
embed_slot(void *context, size_t index, n00bb_abi_graph_slot_t *out)
{
    n00bb_embed_graph_t *graph = context;
    if (index < graph->slots.len) {
        n00bb_embed_slot_t *slot = &graph->slots.data[index];
        *out = (n00bb_abi_graph_slot_t){
            .node = slot->node, .offset = slot->offset, .table = slot->table,
            .kind = slot->kind, .typehash = slot->typehash,
        };
        return true;
    }
    bool ok = graph->legacy && graph->legacy->slot(graph->legacy->context,
        index - graph->slots.len, out);
    if (ok) out->node += graph->legacy_node_base;
    return ok;
}

static uint64_t
embed_extra_type(void *context, size_t index)
{
    n00bb_embed_graph_t *graph = context;
    for (size_t i = 0; i < graph->state->embed_inputs.len; i++) {
        n00bb_embed_parsed_t *parsed = graph->state->embed_inputs.data[i].graph;
        if (!parsed) continue;
        if (index < parsed->logical.len)
            return parsed->logical.data[index].typehash;
        index -= parsed->logical.len;
    }
    return 0;
}

static bool
embed_prepare(n00bb_abi_graph_source_t *source,
    const n00bb_abi_type_components_t *components,
    const n00bb_abi_type_identity_rows_t *types,
    const n00bb_abi_type_layout_rows_t *layouts, ir_module_t *runtime)
{
    n00bb_embed_graph_t *graph = source->context;
    if (!graph->valid || !n00bb_embed_prepare_walk(graph, components, types,
            layouts, runtime)) {
        n00bb_embed_input_t *failed = graph->failed;
        if (!failed && graph->state->embed_inputs.len)
            failed = &graph->state->embed_inputs.data[0];
        report_invalid(graph, failed);
        return false;
    }
    source->edge_count = graph->edges.len
        + (graph->legacy ? graph->legacy->edge_count : 0);
    source->slot_count = graph->slots.len
        + (graph->legacy ? graph->legacy->slot_count : 0);
    return true;
}

const n00bb_abi_graph_source_t *
n00bb_embed_graph_source(core_translation_unit_t *unit,
    n00bb_link_analysis_t *analysis, const n00bb_abi_graph_source_t *legacy)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state || !state->embed_inputs.len) return legacy;
    if (state->embed_graph) {
        n00bb_embed_graph_t *existing = state->embed_graph;
        existing->analysis = analysis;
        existing->legacy = legacy;
        existing->source.node_count = existing->nodes.len
            + (legacy ? legacy->node_count : 0);
        existing->source.edge_count = existing->edges.len
            + (legacy ? legacy->edge_count : 0);
        existing->source.slot_count = existing->slots.len
            + (legacy ? legacy->slot_count : 0);
        return &existing->source;
    }
    n00bb_embed_graph_t *graph = core_alloc(n00bb_embed_graph_t);
    memset(graph, 0, sizeof(*graph));
    graph->unit = unit;
    graph->state = state;
    graph->analysis = analysis;
    graph->legacy = legacy;
    graph->nodes = core_list_new(n00bb_embed_node_t);
    graph->edges = core_list_new(n00bb_embed_edge_t);
    graph->slots = core_list_new(n00bb_embed_slot_t);
    graph->valid = true;
    state->embed_graph = graph;
    size_t extra_types = 0;
    for (size_t i = 0; i < state->embed_inputs.len; i++) {
        n00bb_embed_input_t *input = &state->embed_inputs.data[i];
        bool ok = input->raw ? build_raw(graph, input)
                             : parse_marshal(graph, input);
        graph->valid &= ok && input->expected != nullptr;
        if (!ok || !input->expected) report_invalid(graph, input);
        n00bb_embed_parsed_t *parsed = input->graph;
        if (parsed) extra_types += parsed->logical.len;
    }
    graph->legacy_node_base = graph->nodes.len;
    if (graph->valid) {
        for (size_t i = 0; i < graph->nodes.len; i++) {
            n00bb_embed_node_t *node = &graph->nodes.data[i];
            if (node->typehash && !embed_type(graph, node->typehash)) {
                report_invalid(graph, node->parsed->input);
                graph->valid = false;
                break;
            }
        }
    }
    graph->source = (n00bb_abi_graph_source_t){
        .context = graph,
        .node_count = graph->nodes.len + (legacy ? legacy->node_count : 0),
        .edge_count = graph->edges.len + (legacy ? legacy->edge_count : 0),
        .slot_count = graph->slots.len + (legacy ? legacy->slot_count : 0),
        .root = embed_root, .node = embed_node, .edge = embed_edge,
        .flags = embed_flags, .type = embed_type, .slot = embed_slot,
        .prepare = embed_prepare, .collect_all = true,
        .extra_type_count = extra_types, .extra_type = embed_extra_type,
    };
    return &graph->source;
}

void
n00bb_embed_graph_release(n00bb_tu_state_t *state)
{
    n00bb_embed_graph_t *graph = state ? state->embed_graph : nullptr;
    if (!graph) return;
    for (size_t i = 0; i < state->embed_inputs.len; i++) {
        n00bb_embed_parsed_t *parsed = state->embed_inputs.data[i].graph;
        if (parsed) core_list_free(parsed->logical);
        core_free(parsed);
        state->embed_inputs.data[i].graph = nullptr;
    }
    for (size_t i = 0; i < graph->nodes.len; i++)
        core_free(graph->nodes.data[i].owned);
    core_list_free(graph->nodes);
    core_list_free(graph->edges);
    core_list_free(graph->slots);
    core_free(graph);
    state->embed_graph = nullptr;
}
