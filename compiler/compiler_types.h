#ifndef N00BB_COMPILER_TYPES_H
#define N00BB_COMPILER_TYPES_H

#include "compiler_link.h"
#include "compiler_tu.h"
#include "ir/abcd.h"
#include "ir/pdg.h"

typedef struct n00bb_dispatch_index n00bb_dispatch_index_t;

typedef enum : uint8_t {
    N00BB_TARGET_NONE,
    N00BB_TARGET_METHOD,
    N00BB_TARGET_ENUM,
    N00BB_TARGET_CALLBACK,
    N00BB_TARGET_FUNCTION,
    N00BB_TARGET_REFERENCE,
    N00BB_TARGET_TRAIT,
    N00BB_TARGET_FLAGSET,
    N00BB_TARGET_EQUAL_BY_CMP,
    N00BB_TARGET_CASE,
    N00BB_TARGET_REF_CREATE,
    N00BB_TARGET_REF_PLAIN,
    N00BB_TARGET_ASSIGN,
    N00BB_TARGET_PRIMITIVE,
    N00BB_TARGET_ZEROED,
    N00BB_TARGET_DISTINCT_EQUAL,
    N00BB_TARGET_WRAPPED,
} n00bb_target_kind_t;

typedef struct {
    n00bb_target_kind_t kind;
    th_type *signature;
    th_env_method_t method;
    parse_sym_entry_t *function;
    parse_sym_entry_t *rival;
    ir_func_t *adapter;
    core_string_t trait;
} n00bb_dispatch_target_t;

bool n00bb_wrap_forward_target(n00bb_link_analysis_t *analysis,
    const n00bb_dispatch_index_t *index, th_type *receiver, core_string_t method,
    size_t arity, n00bb_dispatch_target_t *target);

ir_func_t *n00bb_wrapper_adapter_for_module(n00bb_link_analysis_t *analysis,
    core_translation_unit_t *unit, ir_module_t *module, ir_func_t *function, th_type *signature);
bool n00bb_wrapper_requirements(n00bb_link_analysis_t *analysis, ir_func_t *operation,
    th_type *signature, core_list_t(th_trait_requirement) *requirements);
bool n00bb_validate_operation_requirements(n00bb_link_analysis_t *analysis, ir_func_t *operation);
void n00bb_wrapper_bodies(n00bb_link_analysis_t *analysis,
    core_list_t(n00bb_ir_func_ptr_t) *functions);
ir_func_t *n00bb_wrapper_instance(n00bb_link_analysis_t *analysis,
    ir_func_t *function, th_type *signature);
ir_func_t *n00bb_wrapper_operation(n00bb_link_analysis_t *analysis, th_type *receiver,
    core_string_t method, size_t arity);
bool n00bb_wrapper_trait(void *context, th_ctx *types, th_type *receiver,
    core_string_t trait, th_type *methods);

bool n00bb_reference_dispatch(core_string_t method, bool *writable);
th_type *n00bb_trait_contract_named(th_ctx *types, core_string_t name);
th_type *n00bb_integer_promotion(th_ctx *types, th_type *left,
                                 th_type *right);
th_type *n00bb_distinct_underlying(th_ctx *types, th_type *type);
th_type *n00bb_integer_fit(th_ctx *types, __int128 value);
core_string_t n00bb_value_text(core_translation_unit_t *unit,
                               const ir_value_t *value, ir_span_t within);
bool n00bb_integer_range(ir_func_t *function, const ir_value_t *value,
                         const ir_instr_t *at, ir_abcd_range_t *range);
bool n00bb_declared_flagset(n00bb_link_analysis_t *analysis,
                            th_type *receiver);
parse_sym_entry_t *n00bb_flagset_flag(const n00bb_dispatch_index_t *index,
                                      th_type *receiver, core_string_t name);
parse_sym_entry_t *n00bb_case_member(const n00bb_dispatch_index_t *index,
                                     th_type *receiver, core_string_t name,
                                     bool *variant);
bool n00bb_dispatch_target(const n00bb_dispatch_index_t *index,
                           th_type *receiver, core_string_t method,
                           n00bb_dispatch_target_t *target);
bool n00bb_dispatch_target_for(const n00bb_dispatch_index_t *index,
                               th_type *receiver, core_string_t method,
                               size_t arity, n00bb_dispatch_target_t *target);
bool n00bb_overload_target(const n00bb_dispatch_index_t *index,
                           const ir_instr_t *at,
                           n00bb_dispatch_target_t *target);
int n00bb_pattern_order(th_type *first, th_type *second);
const core_string_t *n00bb_numeric_family(core_string_t name, size_t *count);
bool n00bb_assign_target(const n00bb_dispatch_index_t *index,
                         th_type *receiver, core_string_t method,
                         n00bb_dispatch_target_t *target);
typedef struct {
    ir_group_pdg_t *group;
    core_list_t(n00bb_ir_instr_ptr_t) conversions;
    core_list_t(n00bb_ir_instr_ptr_t) outcome_calls;
    n00bb_dispatch_index_t *dispatch;
    bool recovered;
} n00bb_typing_t;

bool n00bb_infer_types(n00bb_link_analysis_t *analysis,
                       core_translation_unit_t *const *units, size_t count,
                       n00bb_typing_t *typing);
bool n00bb_check_variant_arms(n00bb_link_analysis_t *analysis);
bool n00bb_check_field_access(th_ctx *types, n00bb_link_analysis_t *analysis,
    core_translation_unit_t *unit, const ir_instr_t *instruction);
void n00bb_typing_free(n00bb_typing_t *typing);


bool n00bb_infer_function(n00bb_link_analysis_t *analysis, ir_func_t *function,
    n00bb_typing_t *typing);

uint32_t n00bb_wrapper_participant(const ir_func_t *function);
bool n00bb_wrap_bind_function(n00bb_link_analysis_t *analysis, th_type *receiver, uint32_t participant, parse_sym_entry_t *function, n00bb_dispatch_target_t *target);

bool n00bb_wrap_bind_target(n00bb_link_analysis_t *analysis, th_type *receiver, uint32_t participant,
    const n00bb_dispatch_target_t *implementation, n00bb_dispatch_target_t *target);

#endif
