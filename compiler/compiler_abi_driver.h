#pragma once

#include "compiler_tu.h"
#include "abi_emit.h"
#include "llvm_backend.h"
#include "lib/link_unit.h"
#include "parse/commander.h"

core_list_decl(uint64_t);

typedef struct {
    uint64_t storage_key;
    uint64_t typehash;
    core_string_t type;
} n00bb_abi_global_type_t;

core_list_decl(n00bb_abi_global_type_t);

typedef struct n00bb_abi_generation_t {
    core_list_t(core_string_t) modules;
    core_list_t(uint64_t) typehashes;
    core_list_t(n00bb_abi_global_type_t) globals;
} n00bb_abi_generation_t;

n00bb_abi_generation_t n00bb_abi_generation_copy(
    const n00bb_abi_generation_t *generation);
void n00bb_abi_generation_release(n00bb_abi_generation_t *generation);

bool n00bb_emit_abi_artifacts(core_link_unit_t *link,
                              n00bb_link_analysis_t *analysis,
                              bool debug_enabled);
bool n00bb_register_library_abi(core_link_unit_t *link,
                                n00bb_link_analysis_t *analysis);
bool n00bb_write_module_abi_artifacts(core_link_unit_t *link,
                                      core_string_t directory,
                                      core_diagnostics_t *diagnostics);
bool n00bb_write_library_abi_artifact(core_link_unit_t *link,
                                      n00bb_link_analysis_t *analysis,
                                      const core_target_desc_t *target,
                                      parse_cmdr_result_t *args,
                                      core_diagnostics_t *diagnostics);
typedef struct {
    uint8_t *object;
    size_t object_bytes;
    n00bb_llvm_type_index_t *type_indices;
    size_t type_index_count;
    n00bb_llvm_global_binding_t *globals;
    size_t global_count;
    n00bb_llvm_finalizer_binding_t *finalizers;
    size_t finalizer_count;
    n00bb_llvm_finalizer_binding_t *boxed_addresses;
    size_t boxed_address_count;
    n00bb_llvm_finalizer_binding_t *boxed_mutable_addresses;
    size_t boxed_mutable_address_count;
    n00bb_llvm_function_binding_t *functions;
    size_t function_count;
} n00bb_linked_program_t;

bool n00bb_link_program(core_link_unit_t *link,
                        n00bb_link_analysis_t *analysis,
                        core_translation_unit_t *const *order, size_t count,
                        n00bb_linked_program_t *out,
                        core_diagnostics_t *diagnostics);
void n00bb_linked_program_release(n00bb_linked_program_t *program);
bool n00bb_program_initializers(n00bb_link_analysis_t *analysis,
                                core_translation_unit_t *const *order,
                                size_t count, core_string_t *names,
                                size_t *out_count,
                                core_diagnostics_t *diagnostics);
