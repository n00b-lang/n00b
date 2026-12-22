#pragma once

#include "abi_storage.h"
#include "static_support.h"
#include "compiler_embed.h"

static inline uint32_t
read32(const uint8_t *at)
{
    return (uint32_t)at[0] | (uint32_t)at[1] << 8
        | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

static inline uint64_t
read64(const uint8_t *at)
{
    return (uint64_t)read32(at) | (uint64_t)read32(at + 4) << 32;
}

typedef struct {
    uint32_t stream_type;
    uint64_t typehash;
    uint32_t runtime_type;
} n00bb_embed_logical_t;
core_list_decl(n00bb_embed_logical_t);

typedef struct n00bb_embed_parsed_t n00bb_embed_parsed_t;

typedef struct {
    const uint8_t *bytes;
    uint8_t *owned;
    size_t size;
    uint32_t alignment;
    uint64_t typehash;
    uint32_t flags;
    uint32_t wire_offset;
    uint32_t type_index;
    n00bb_embed_parsed_t *parsed;
} n00bb_embed_node_t;
core_list_decl(n00bb_embed_node_t);

typedef struct {
    size_t source;
    uint64_t source_offset;
    size_t target;
    uint64_t target_offset;
} n00bb_embed_edge_t;
core_list_decl(n00bb_embed_edge_t);

typedef struct {
    size_t node;
    uint64_t offset;
    uint32_t table;
    uint32_t kind;
    uint64_t typehash;
} n00bb_embed_slot_t;
core_list_decl(n00bb_embed_slot_t);

struct n00bb_embed_parsed_t {
    n00bb_embed_input_t *input;
    size_t node_start;
    size_t root;
    uint32_t base_address;
    core_list_t(n00bb_embed_logical_t) logical;
    bool prepared;
};

typedef struct {
    core_translation_unit_t *unit;
    n00bb_tu_state_t *state;
    n00bb_link_analysis_t *analysis;
    const n00bb_abi_graph_source_t *legacy;
    n00bb_abi_graph_source_t source;
    core_list_t(n00bb_embed_node_t) nodes;
    core_list_t(n00bb_embed_edge_t) edges;
    core_list_t(n00bb_embed_slot_t) slots;
    size_t legacy_node_base;
    bool valid;
    n00bb_embed_input_t *failed;
} n00bb_embed_graph_t;

bool n00bb_embed_prepare_walk(n00bb_embed_graph_t *graph,
    const n00bb_abi_type_components_t *components,
    const n00bb_abi_type_identity_rows_t *types,
    const n00bb_abi_type_layout_rows_t *layouts, ir_module_t *runtime);
void n00bb_embed_graph_release(n00bb_tu_state_t *state);
