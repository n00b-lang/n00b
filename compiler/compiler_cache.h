#ifndef N00BB_COMPILER_CACHE_H
#define N00BB_COMPILER_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compiler_link.h"
#include "specialize.h"
#include "llvm_backend.h"
#include "ir/archive.h"
#include "ir/ir.h"
#include "lib/link_unit.h"
#include "lib/list.h"
#include "parse/commander.h"
#include "th/environment.h"

typedef struct {
    core_string_t module;
    const uint8_t *object;
    size_t object_bytes;
    const uint8_t *abi;
    size_t abi_bytes;
    const uint8_t *mutators;
    size_t mutators_bytes;
    const uint8_t *dependencies;
    size_t dependencies_bytes;
    uint64_t native_key;
    uint64_t native_semantic;
    uint64_t native_compiler;
    uint64_t dependencies_hash;
    uint64_t content_hash;
    ir_module_t *ir;
} n00bb_cache_module_object_t;
core_list_decl(n00bb_cache_module_object_t);

typedef struct n00bb_cache_t n00bb_cache_t;

typedef bool (*n00bb_cache_locate_fn)(void *context, core_string_t module,
                                      core_string_t *path);

void n00bb_symbol_use_key(core_buffer_t *out,
                          const core_translation_unit_t *unit,
                          const parse_scope_t *scope,
                          const parse_sym_entry_t *symbol);

n00bb_cache_t *n00bb_cache_open(core_string_t root_path,
                                core_string_t root_text,
                                parse_cmdr_result_t *args,
                                core_string_t triple, ir_ctx_t *ir_context,
                                n00bb_cache_locate_fn locate,
                                void *locate_context,
                                core_string_t libraries,
                                core_string_t bypass);
bool n00bb_cache_name_listed(core_string_t list, core_string_t name);
bool n00bb_cache_bypasses(const n00bb_cache_t *cache, core_string_t name);
bool n00bb_cache_library_module(const n00bb_cache_t *cache,
                                core_string_t module);
bool n00bb_cache_module_source(const n00bb_cache_t *cache,
                               core_string_t module, core_string_t *path,
                               uint64_t *source_hash,
                               core_string_t generated[3]);
bool n00bb_cache_module_changed(const n00bb_cache_t *cache,
                                const core_translation_unit_t *unit);
bool n00bb_cache_module_section(const n00bb_cache_t *cache,
                                core_string_t module, core_string_t kind,
                                const uint8_t **data, size_t *length,
                                const th_type_reader_t **types);
bool n00bb_cache_record_section(const n00bb_cache_t *cache,
                                core_string_t module, core_string_t kind,
                                const uint8_t **data, size_t *length,
                                const th_type_reader_t **types);
void n00bb_cache_record_put(n00bb_cache_t *cache, core_string_t module,
                            core_string_t kind, const core_buffer_t *bytes);
bool n00bb_cache_replay_warnings(const n00bb_cache_t *cache,
                                 const core_translation_unit_t *unit,
                                 core_diagnostics_t *into);
void n00bb_cache_free(n00bb_cache_t *cache);
size_t n00bb_cache_interface_count(const n00bb_cache_t *cache);
const th_env *n00bb_cache_interface(const n00bb_cache_t *cache,
                                    size_t index);
bool n00bb_cache_has_module(const n00bb_cache_t *cache,
                            core_string_t module);
void n00bb_cache_skip_store(n00bb_cache_t *cache, core_string_t module);
void n00bb_cache_note_native_refresh(n00bb_cache_t *cache,
                                     core_string_t modules,
                                     core_string_t semantic);
typedef bool (*n00bb_cache_module_used_fn)(void *context,
                                           core_string_t module);
bool n00bb_cache_load_ir(n00bb_cache_t *cache, ir_module_lookup_fn lookup,
                         n00bb_cache_module_used_fn used, void *context);
bool n00bb_cache_interface_has_module(const n00bb_cache_t *cache,
                                      size_t index, core_string_t module);
ir_module_t *n00bb_cache_module(const n00bb_cache_t *cache,
                                core_string_t module);
const th_type *n00bb_cache_type(n00bb_cache_t *cache, uint64_t hash);
bool n00bb_cache_owns(const n00bb_cache_t *cache, const ir_module_t *module);
bool n00bb_cache_module_object(const n00bb_cache_t *cache,
                               core_string_t module,
                               n00bb_cache_module_object_t *object);
core_string_t n00bb_cache_embed_path(const n00bb_cache_t *cache,
    core_string_t module, size_t ordinal);
core_list_decl(n00bb_specialization_seed_t);
void n00bb_cache_seeds(const n00bb_cache_t *cache, th_ctx *types,
    ir_module_lookup_fn lookup, void *context,
    core_list_t(n00bb_specialization_seed_t) *seeds);
bool n00bb_cache_instance_object(n00bb_cache_t *cache,
    core_link_unit_t *link, n00bb_link_analysis_t *analysis,
    const n00bb_specialization_t *item, n00bb_cache_module_object_t *object);
uint64_t n00bb_cache_native_identity(n00bb_cache_t *cache,
    core_link_unit_t *link, n00bb_link_analysis_t *analysis,
    core_string_t module);
bool n00bb_cache_native_provider(n00bb_cache_t *cache, uint64_t key,
    n00bb_cache_module_object_t *object);
bool n00bb_cache_native_provider_candidates(n00bb_cache_t *cache,
    core_string_t symbol, uint64_t **keys, size_t *count);
uint64_t n00bb_cache_content_hash(const n00bb_cache_module_object_t *object);
bool n00bb_cache_native_plan_load(n00bb_cache_t *cache, uint64_t identity,
    uint64_t **adopted, size_t *count, uint8_t **root_manifest,
    size_t *root_manifest_bytes);
void n00bb_cache_native_plan_store(n00bb_cache_t *cache, uint64_t identity,
    const n00bb_cache_module_object_t *adopted, size_t count,
    const uint8_t *root_manifest, size_t root_manifest_bytes);
bool n00bb_cache_snapshot(n00bb_cache_t *cache, core_link_unit_t *link,
                          n00bb_link_analysis_t *analysis, bool clean_only);
void n00bb_cache_capture_summaries(n00bb_cache_t *cache,
                                   n00bb_link_analysis_t *analysis,
                                   uint8_t phase);
void n00bb_cache_set_check_only(bool check_only);
bool n00bb_cache_is_check_only(void);
void n00bb_cache_note_wrap_refresh(n00bb_cache_t *cache,
                                   core_string_t module);
bool n00bb_cache_refresh_snapshots(n00bb_cache_t *cache,
                                   n00bb_link_analysis_t *analysis);
bool n00bb_cache_store(n00bb_cache_t *cache, core_link_unit_t *link,
                       n00bb_link_analysis_t *analysis,
                       const n00bb_cache_module_object_t *objects,
                       size_t object_count);

#endif
