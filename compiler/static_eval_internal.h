#pragma once

#include "static_eval.h"
#include "abi_storage.h"

typedef enum {
    EVAL_INIT,
    EVAL_CELL,
    EVAL_FUNCTION,
    EVAL_TYPE,
    EVAL_MISSING,
    EVAL_RICH,
    EVAL_COMPOSITE,
    EVAL_ZERO,
    EVAL_MEMORY,
    EVAL_BOXED,
    EVAL_CALLBACK,
    EVAL_METHOD,
    EVAL_ADDRESS,
} eval_kind_t;

typedef struct eval_value_t eval_value_t;
typedef struct eval_cell_t eval_cell_t;
typedef struct eval_composite_t eval_composite_t;
typedef struct {
    core_string_t bytes;
    size_t offset;
} eval_memory_t;
typedef struct {
    eval_value_t *value;
    th_type *type;
} eval_boxed_t;
typedef struct {
    ir_func_t *handler;
    th_type *type;
    eval_value_t *environment;
} eval_callback_t;
typedef struct {
    core_string_t name;
    th_type *receiver;
} eval_method_t;

struct eval_composite_t {
    ir_global_init_kind_t kind;
    th_type *type;
    eval_value_t **items;
    core_string_t *members;
    size_t count;
    bool sparse;
};

struct eval_cell_t {
    ir_global_init_value_t *value;
    eval_value_t *content;
    ir_global_t *global;
    eval_cell_t *parent;
    core_string_t member;
    th_type *type;
    size_t index;
    bool by_index;
    bool initialized;
};

struct eval_value_t {
    eval_kind_t kind;
    th_type *value_type;
    union {
        ir_global_init_value_t *init;
        eval_cell_t *cell;
        ir_func_t *function;
        th_type *type;
        struct {
            eval_value_t *body;
            th_type *type;
        } rich;
        eval_composite_t *composite;
        eval_memory_t memory;
        eval_boxed_t boxed;
        eval_callback_t callback;
        eval_method_t method;
        ir_uint_t address;
    };
};

bool n00bb_static_eval_publish(n00bb_link_analysis_t *analysis,
    core_translation_unit_t *unit, ir_global_t *global, eval_value_t *value);
const n00bb_abi_graph_source_t *n00bb_static_eval_graph(
    core_translation_unit_t *unit, n00bb_link_analysis_t *analysis);
void n00bb_static_eval_function_roots(n00bb_link_analysis_t *analysis,
    core_list_t(n00bb_ir_func_ptr_t) *roots);
void n00bb_static_eval_callback_handlers(n00bb_link_analysis_t *analysis);
