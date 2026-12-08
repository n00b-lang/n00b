#pragma once

#include "lib/module.h"
#include "parse/grammar.h"
#include "parse/tree.h"
#include "parse/symtab.h"

typedef enum {
    N00BB_WRAP_FUNCTION,
    N00BB_WRAP_CALL,
} n00bb_wrap_attachment_t;

typedef enum {
    N00BB_STORAGE_NONE,
    N00BB_STORAGE_ALLOCATE,
    N00BB_STORAGE_INITIALIZE,
    N00BB_STORAGE_FINALIZE,
    N00BB_STORAGE_RELEASE,
    N00BB_STORAGE_INVALID,
} n00bb_storage_target_t;

core_string_t n00bb_storage_target_name(n00bb_storage_target_t);
n00bb_storage_target_t n00bb_wrap_storage_target(parse_grammar_t *, parse_tree_t *);
bool n00bb_wrap_uses_storage(parse_grammar_t *, parse_tree_t *);


typedef struct {
    parse_tree_t *node;
    parse_tree_t *target;
    parse_tree_t *signature;
    parse_tree_t *predicate;
    parse_tree_t *guard;
    parse_tree_t *body;
    core_string_t participant;
    core_string_t descriptor;
    core_string_t scope;
    n00bb_wrap_attachment_t attachment;
    n00bb_storage_target_t storage;
    uint32_t ordinal;
} n00bb_wrap_clause_t;

bool n00bb_wrap_constructor(const n00bb_wrap_clause_t *clause);
bool n00bb_wrap_allocate_hook(const n00bb_wrap_clause_t *clause);
struct n00bb_link_analysis_t;
th_type *n00bb_wrapper_input_type(struct n00bb_link_analysis_t *, th_type *);
parse_tree_t *n00bb_wrap_body_with(parse_grammar_t *, parse_tree_t *);

typedef struct {
    core_string_t source;
    parse_tree_t *declaration;
    parse_sym_entry_t *symbol;
    parse_tree_t *constraints;
    th_trait_requirement *type_requirements;
    size_t type_requirement_count;
    bool constraints_bound;
    th_type *field_requirements;
    parse_tree_t *config_helper;
    parse_tree_t *before_helper;
    parse_tree_t *after_helper;
    parse_tree_t *finalize_helper;
    parse_tree_t *finalizer_declaration;
    parse_tree_t *config;
    parse_tree_t *before;
    parse_tree_t *after;
    parse_tree_t *finalize;
    n00bb_wrap_clause_t *clauses;
    size_t clause_count;
    size_t clause_capacity;
    parse_tree_t **requirements;
    size_t requirement_count;
    size_t requirement_capacity;
} n00bb_wrap_declaration_t;

bool n00bb_wrap_template(parse_grammar_t *grammar, parse_tree_t *node);
bool n00bb_wrap_collect(parse_grammar_t *grammar,
                         core_translation_unit_t *unit, parse_tree_t *node);
const n00bb_wrap_declaration_t *n00bb_wrap_declaration(
    const parse_sym_entry_t *symbol);
bool n00bb_wrap_error(core_translation_unit_t *unit, parse_tree_t *node,
                       bool unsupported, core_string_t message);

bool n00bb_wrap_restore(core_translation_unit_t *unit, parse_sym_entry_t *symbol,
                         const uint8_t *data, size_t size);

parse_tree_t *n00bb_wrap_parse_tree(parse_grammar_t *grammar, core_string_t source);

bool n00bb_wrap_validate_inner(core_translation_unit_t *unit,
    parse_tree_t *site, parse_sym_entry_t *wrapper, th_type *inner);

bool n00bb_wrap_resolve_constraints(parse_grammar_t *grammar,
    core_translation_unit_t *unit, parse_tree_t *node);

#define N00BB_WRAP_CALLBACK_KEY CORE_STRING_STATIC("n00bb.wrapper-callback")
#define N00BB_WRAP_FINALIZE_HOOK_KEY CORE_STRING_STATIC("n00bb.wrapper-finalize-hook")
#define N00BB_WRAP_FINALIZER_KEY CORE_STRING_STATIC("n00bb.wrapper-finalizer")
#define N00BB_WRAP_INNER_ALLOCATION_KEY CORE_STRING_STATIC("n00bb.wrapper-inner-allocation")

#define N00BB_WRAPPED_CONSTRUCTOR_KEY CORE_STRING_STATIC("n00bb.wrapped-constructor")

bool n00bb_wrap_prepare_hooks(core_translation_unit_t *unit);
bool n00bb_semantic_generated_declaration(core_translation_unit_t *unit, parse_tree_t *node, bool body);

bool n00bb_wrap_mentions(parse_tree_t *node, core_string_t name);

bool n00bb_semantic_type_template(core_translation_unit_t *unit, parse_tree_t *node, parse_tree_t *owner);
bool n00bb_wrap_bind_fields(core_translation_unit_t *unit, parse_tree_t *node);
bool n00bb_wrap_fields_metadata(core_translation_unit_t *unit, parse_sym_entry_t *symbol, core_buffer_t *out);
bool n00bb_wrap_restore_fields(core_translation_unit_t *unit, parse_sym_entry_t *symbol, const uint8_t *data, size_t size);

bool n00bb_wrap_zero_field(core_translation_unit_t *unit, th_type *type, uint32_t depth);

bool n00bb_wrap_method_requirement(core_translation_unit_t *unit, const th_trait_requirement *requirement);
bool n00bb_wrap_validate_bounds(core_translation_unit_t *unit, parse_tree_t *site, parse_sym_entry_t *symbol, th_type *inner);

bool n00bb_declare_wrapper_parameter(core_translation_unit_t *unit, parse_sym_entry_t *symbol);
bool n00bb_semantic_trait_ahead(core_translation_unit_t *unit, parse_sym_entry_t *symbol);

bool n00bb_wrap_prepare_constraints(core_translation_unit_t *unit, parse_tree_t *node);
core_string_t *n00bb_trait_name_parts(parse_tree_t *node, size_t *count);

#define N00BB_WRAP_METADATA_VERSION 11

#define N00BB_WRAP_DEFAULTS_KEY CORE_STRING_STATIC("n00bb.wrapper-defaults")
#define N00BB_WRAP_DEFAULT_SELF_KEY CORE_STRING_STATIC("n00bb.wrapper-default-self")
#define N00BB_WRAP_CONTEXT_KEY CORE_STRING_STATIC("n00bb.wrapper-context")

#define N00BB_WRAP_SPECIALIZE_KEY CORE_STRING_STATIC("n00bb.wrapper-specialize")

#define N00BB_WRAP_DEFAULT_FACTORY_KEY CORE_STRING_STATIC("n00bb.wrapper-default-factory")

#define N00BB_WRAP_FIELD_OPERATION_KEY CORE_STRING_STATIC("n00bb.wrapper-field-operation")

#define N00BB_WRAP_OPERATION_TYPE_KEY CORE_STRING_STATIC("n00bb.wrapper-operation-type")
#define N00BB_WRAP_OPERATION_TARGET_KEY CORE_STRING_STATIC("n00bb.wrapper-operation-target")
#define N00BB_WRAP_BOUND_TARGET_KEY CORE_STRING_STATIC("n00bb.wrapper-bound-target")
#define N00BB_WRAP_OPERATION_GUARD_KEY CORE_STRING_STATIC("n00bb.wrapper-operation-guard")

#define N00BB_WRAP_FORWARD_OPTIONALS_KEY CORE_STRING_STATIC("n00bb.wrapper-forward-optionals")

struct n00bb_link_analysis_t;
bool n00bb_validate_wrapped_constructors(struct n00bb_link_analysis_t *analysis);

#define N00BB_WRAP_FUNCTION_BINDING_KEY CORE_STRING_STATIC("n00bb.wrapper-function-binding")
#define N00BB_WRAP_DEFINITION_KEY CORE_STRING_STATIC("n00bb.wrapper-definition")
bool n00bb_semantic_generated_body(core_translation_unit_t *unit, parse_tree_t *node);
bool n00bb_wrap_bind_inner(core_translation_unit_t *unit, parse_sym_entry_t *symbol, th_type *inner);

bool n00bb_wrap_function_handlers(const n00bb_wrap_declaration_t *wrapper);

th_type *n00bb_wrapper_arguments_type(th_ctx *types, th_type *signature);
th_type *n00bb_wrapper_arguments_signature(th_type *type);
struct ir_func_t;
bool n00bb_wrap_bindings(parse_grammar_t *grammar, const n00bb_wrap_clause_t *clause,
    const struct ir_func_t *target, th_type *signature, uint32_t participant, parse_tree_t **aliases, bool *matches);
struct ir_instr_t;
bool n00bb_wrap_argument_specialization(struct ir_func_t *function, const struct ir_instr_t *call);

#define N00BB_WRAP_ARGUMENTS_FUNCTION_KEY CORE_STRING_STATIC("n00bb.wrapper-arguments-function")

#define N00BB_WRAP_ARGUMENTS_BOUND_KEY CORE_STRING_STATIC("n00bb.wrapper-arguments-bound")

#define N00BB_WRAP_SLOT_ACCESS_KEY CORE_STRING_STATIC("n00bb.wrapper-slot-access")

#define N00BB_WRAP_VIEW_SLOT_KEY CORE_STRING_STATIC("n00bb.wrapper-view-slot")

#define N00BB_WRAP_NEXT_KEY CORE_STRING_STATIC("n00bb.wrapper-next")

#define N00BB_WRAP_HANDLER_TYPE_KEY CORE_STRING_STATIC("n00bb.wrapper-handler-type")
#define N00BB_WRAP_HANDLER_ARGUMENT_KEY CORE_STRING_STATIC("n00bb.handler-argument")
#define N00BB_WRAP_HANDLER_FIELD_KEY CORE_STRING_STATIC("n00bb.handler-field")

#define N00BB_WRAP_CONSTRUCTED_TYPE_KEY CORE_STRING_STATIC("n00bb.wrapper-constructed-type")
#define N00BB_WRAP_SELECTED_CLAUSE_KEY CORE_STRING_STATIC("n00bb.wrapper-selected-clause")

#define N00BB_WRAP_EVIDENCE_KEY CORE_STRING_STATIC("n00bb.wrapper-selection-evidence")
#define N00BB_WRAP_INNER_ROLE_KEY CORE_STRING_STATIC("n00bb.wrapper-inner-role")
#define N00BB_WRAP_INNER_EFFECTS_KEY CORE_STRING_STATIC("n00bb.wrapper-inner-effects")

#define N00BB_WRAP_PARTICIPANT_KEY CORE_STRING_STATIC("n00bb.wrapper-participant")

#define N00BB_WRAP_CALL_CANDIDATE_KEY CORE_STRING_STATIC("n00bb.wrapper-call-candidate")

#define N00BB_WRAP_REQUIREMENTS_KEY CORE_STRING_STATIC("n00bb.wrapper-requirements")

#define N00BB_WRAP_OWNED_PARAMETERS_KEY CORE_STRING_STATIC("n00bb.wrapper-owned-parameters")
#define N00BB_WRAP_OWNED_TRANSFER_KEY CORE_STRING_STATIC("n00bb.wrapper-owned-transfer")
bool n00bb_initialize_owned_argument_views(struct ir_func_t *function);
bool n00bb_transfer_owned_argument_views(struct ir_func_t *function, core_buffer_t *failure);

#define N00BB_WRAP_PARTIAL_TRANSFER_KEY CORE_STRING_STATIC("n00bb.wrapper-partial-transfer")

#define N00BB_WRAP_RESOURCE_KEY CORE_STRING_STATIC("n00bb.wrapper-resource")
#define N00BB_WRAP_ENTRY_BODY_KEY CORE_STRING_STATIC("n00bb.wrapper-entry-body")
#define N00BB_WRAP_RAW_BODY_KEY CORE_STRING_STATIC("n00bb.wrapper-raw-body")
#define N00BB_WRAP_CHAIN_KEY CORE_STRING_STATIC("n00bb.wrapper-chain")

bool n00bb_validate_resource_recipe(struct n00bb_link_analysis_t *analysis,
    core_translation_unit_t *unit, const n00bb_wrap_clause_t *clause, struct ir_func_t *helper, struct ir_func_t *operation);
bool n00bb_coordinate_wrapper_resources(struct n00bb_link_analysis_t *analysis, struct ir_func_t *operation);

bool n00bb_concrete_specialization_required(struct ir_func_t *function, core_dict_t *memo);

bool n00bb_wrap_type_has_resources(struct n00bb_link_analysis_t *analysis, th_type *type);

struct ir_summaries_t;

#define N00BB_WRAP_CALL_TARGET_KEY CORE_STRING_STATIC("n00bb.wrapper-call-target")
#define N00BB_WRAP_CALL_SELF_KEY CORE_STRING_STATIC("n00bb.wrapper-call-self")
#define N00BB_WRAP_CALL_CONTEXT_KEY CORE_STRING_STATIC("n00bb.wrapper-call-context")
#define N00BB_WRAP_CALL_ORIGIN_KEY CORE_STRING_STATIC("n00bb.wrapper-call-origin")
#define N00BB_WRAP_CALLS_WOVEN_KEY CORE_STRING_STATIC("n00bb.wrapper-calls-woven")

bool n00bb_weave_internal_calls(struct n00bb_link_analysis_t *analysis, struct ir_func_t *operation,
    const n00bb_wrap_declaration_t *wrapper, struct ir_summaries_t *summaries);
bool n00bb_call_clause_matches(struct n00bb_link_analysis_t *analysis,
    const n00bb_wrap_declaration_t *wrapper, const n00bb_wrap_clause_t *clause,
    struct ir_func_t *target, th_type *signature, th_type *inner,
    struct ir_summaries_t *summaries, const struct ir_instr_t *site, bool *matches);
bool n00bb_emit_call_interceptor(struct n00bb_link_analysis_t *analysis,
    struct ir_func_t *operation, const n00bb_wrap_declaration_t *wrapper,
    const n00bb_wrap_clause_t *clause, struct ir_func_t *continuation);

#define N00BB_WRAP_SCOPES_KEY CORE_STRING_STATIC("n00bb.wrapper-scopes")
bool n00bb_weave_scoped_calls(struct n00bb_link_analysis_t *analysis,
    struct ir_summaries_t *previous);

#define N00BB_WRAP_CALL_SIGNATURE_KEY CORE_STRING_STATIC("n00bb.wrapper-call-signature")
#define N00BB_WRAP_CALL_CAPTURE_KEY CORE_STRING_STATIC("n00bb.wrapper-call-capture")
#define N00BB_WRAP_CALL_PROVENANCE_KEY CORE_STRING_STATIC("n00bb.wrapper-call-provenance")

#define N00BB_WRAP_CALL_CALLEE_KEY CORE_STRING_STATIC("n00bb.wrapper-call-callee")

#define N00BB_WRAP_STORAGE_KIND_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-kind")
#define N00BB_WRAP_STORAGE_PAYLOAD_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-payload")
#define N00BB_WRAP_STORAGE_LAYER_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-layer")
#define N00BB_WRAP_STORAGE_BOUND_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-bound")

#define N00BB_WRAP_STORAGE_BINDING_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-binding")

#define N00BB_WRAP_STORAGE_CONTEXT_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-context")

#define N00BB_WRAP_STORAGE_FINALIZER_KEY CORE_STRING_STATIC("n00bb.wrapper-storage-finalizer")

bool n00bb_storage_protocol_instruction(const struct ir_instr_t *instruction);

#define N00BB_WRAP_SHADOW_TRAIT_KEY CORE_STRING_STATIC("n00bb.wrapper-shadow-trait")
#define N00BB_WRAP_SHADOW_IMPL_KEY CORE_STRING_STATIC("n00bb.wrapper-shadow-implementation")
struct ir_func_t *n00bb_wrap_shadow_implementation(struct n00bb_link_analysis_t *analysis,
    th_type *receiver, core_string_t trait, core_string_t method);

#define N00BB_WRAP_PAYLOAD_NAME CORE_STRING_STATIC("__wrap_Payload")
