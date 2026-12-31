#ifndef N00BB_COMPILER_WRAP_H
#define N00BB_COMPILER_WRAP_H

#include "compiler_tu.h"
#include "wrap_archive.h"


typedef enum {
    N00BB_WRAP_ATTACHMENT_FUNCTION,
    N00BB_WRAP_ATTACHMENT_CALL,
} n00bb_wrap_attachment_t;

typedef struct {
    parse_tree_t *node;
    parse_tree_t *target;
    parse_tree_t *signature;
    parse_tree_t *function_result;
    parse_tree_t *predicate;
    parse_tree_t *body;
    core_string_t scope;
    n00bb_wrap_attachment_t attachment;
    uint32_t ordinal;
    core_string_t archived_target;
    th_type *archived_receiver;
    const n00bb_wrap_pred_t *archived_predicate;
    n00bb_wrap_template_record_t *templates;
    size_t template_count;
    bool archived;
    bool archived_body;
    bool archived_proceeds;
} n00bb_wrap_clause_t;

typedef struct n00bb_wrap_declaration_t n00bb_wrap_declaration_t;

struct n00bb_wrap_declaration_t {
    core_translation_unit_t *unit;
    parse_sym_entry_t *symbol;
    parse_tree_t *declaration;
    parse_scope_t *member_scope;
    n00bb_wrap_clause_t *clauses;
    size_t clause_count;
    bool constructor_seen;
};

#define N00BB_WRAP_DECLARATION_KEY CORE_STRING_STATIC("n00bb.wrap.declaration")

#define N00BB_WRAP_EMBED_INNER CORE_STRING_STATIC("__inner")

#define N00BB_WRAP_LAYER_NAME CORE_STRING_STATIC("__wrap_Layer")

const n00bb_wrap_declaration_t *n00bb_wrap_declaration(
    const parse_sym_entry_t *symbol);

core_string_t n00bb_wrap_clause_target(const n00bb_wrap_clause_t *clause);
bool n00bb_wrap_clause_has_body(const n00bb_wrap_clause_t *clause);

const n00bb_wrap_declaration_t *n00bb_wrap_self_type(
    core_translation_unit_t *unit, th_type *type);

const n00bb_wrap_declaration_t *n00bb_wrap_layer_declaration(
    core_translation_unit_t *unit, th_type *layer);

const n00bb_wrap_clause_t *n00bb_wrap_find_clause(
    const n00bb_wrap_declaration_t *wrapper, core_string_t target);

const n00bb_wrap_clause_t *n00bb_wrap_find_clause_for_inner(
    core_translation_unit_t *unit, const n00bb_wrap_declaration_t *wrapper,
    th_type *inner, core_string_t target);

bool n00bb_wrap_clause_matches_inner(core_translation_unit_t *unit,
    const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause, th_type *inner);

struct n00bb_cache_t;
bool n00bb_wrap_archive_module(n00bb_tu_state_t *state, core_buffer_t *out);
bool n00bb_wrap_restore_interface(const struct n00bb_cache_t *cache,
    core_translation_unit_t *unit, const uint8_t *linked, size_t linked_size);

struct n00bb_link_analysis_t;
const n00bb_wrap_clause_t *n00bb_wrap_select_clause(
    struct n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
    const n00bb_wrap_declaration_t *wrapper, th_type *inner,
    core_string_t method);

bool n00bb_wrap_route_effects(
    struct n00bb_link_analysis_t *analysis);

th_type *n00bb_wrap_layer_inner(th_ctx *types, th_type *layer);

th_type *n00bb_wrap_close_inner_signature(th_ctx *types, th_type *signature,
                                          th_type *inner);

bool n00bb_wrap_is_layer_type(th_ctx *types, th_type *type);

bool n00bb_wrap_collect(parse_grammar_t *grammar,
                         core_translation_unit_t *unit, parse_tree_t *node);

th_type *n00bb_wrap_layer_type(core_translation_unit_t *unit,
                                const n00bb_wrap_declaration_t *wrapper,
                                th_type *inner);

struct ir_func_t *n00bb_wrap_inner_method(
    struct n00bb_link_analysis_t *analysis, th_type *receiver,
    core_string_t method);

struct ir_lowerer_t;
struct ir_ctx_t;
struct ir_func_t;
core_list_decl(core_translation_unit_ptr_t);
bool n00bb_wrap_validate_deferred_instances(
    struct n00bb_link_analysis_t *analysis);
bool n00bb_wrap_lower_deferred_templates(struct ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, struct n00bb_link_analysis_t *analysis,
    struct ir_ctx_t *ir_context);
bool n00bb_wrap_lower_templates(struct ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, struct n00bb_link_analysis_t *analysis,
    struct ir_ctx_t *ir_context);

struct ir_func_t *n00bb_wrap_lower_init_clause(struct ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, core_translation_unit_t *unit,
    core_list_t(core_translation_unit_ptr_t) *units, struct ir_ctx_t *ir_context,
    const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause, th_type *layer);

struct ir_func_t *n00bb_wrap_lower_func_clause(struct ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, core_translation_unit_t *unit,
    core_list_t(core_translation_unit_ptr_t) *units, struct ir_ctx_t *ir_context,
    const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause, th_type *layer,
    th_type *ret, th_type *error, core_string_t method);

bool n00bb_wrap_lower_func_clauses(struct ir_lowerer_t *lowerer,
    parse_grammar_t *grammar, core_translation_unit_t *unit,
    core_list_t(core_translation_unit_ptr_t) *units, struct ir_ctx_t *ir_context,
    th_type *layer, const n00bb_wrap_declaration_t *wrapper);

#include "ir/builder.h"

ir_value_t *n00bb_wrap_inner_view(ir_lower_context_t *context,
    ir_value_t *source, ir_span_t span);

ir_func_t *n00bb_wrap_default_allocate(ir_lower_context_t *context,
    th_type *layer, ir_span_t span);

bool n00bb_wrap_function_target(const ir_func_t *function,
    core_string_t target);

bool n00bb_wrap_memory_manager_hook(const ir_func_t *function);

ir_value_t *n00bb_wrap_finalize_storage(ir_lower_context_t *context,
    ir_func_t *caller, ir_value_t *raw, th_type *result_type,
    ir_span_t span);

ir_func_t *n00bb_wrap_release_for_cast(ir_instr_t *cast,
    ir_instr_t **source, ir_value_t **storage);

bool n00bb_wrap_emit_release(ir_lower_context_t *context,
    ir_func_t *release, ir_value_t *storage, ir_span_t span);

ir_lower_result_t n00bb_wrap_construct_layer(
    ir_lower_context_t *context, parse_visit_t *visit,
    th_type *layer, ir_span_t span);
ir_lower_result_t n00bb_wrap_construct_callback_layer(
    ir_lower_context_t *context, parse_visit_t *visit, th_type *layer,
    ir_value_t *callback, const n00bb_deferred_callback_t *deferred,
    ir_span_t span);

bool n00bb_wrap_clause_body(parse_grammar_t *grammar, parse_tree_t *body);
bool n00bb_wrap_clause_optional_proceed(parse_grammar_t *grammar,
    const n00bb_wrap_clause_t *clause);

ir_lower_result_t n00bb_wrap_lower_proceed(
    ir_lower_context_t *context, parse_visit_t *visit, ir_span_t span);

#endif
