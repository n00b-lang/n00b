#ifndef N00BB_NATIVE_DEPENDENCIES_H
#define N00BB_NATIVE_DEPENDENCIES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/buffer.h"
#include "lib/target.h"
#include "compiler_cache.h"

typedef struct n00bb_native_dependencies_t n00bb_native_dependencies_t;

n00bb_native_dependencies_t *n00bb_native_dependencies_new(bool enabled,
                                                            bool verbose);
void n00bb_native_dependencies_free(n00bb_native_dependencies_t *report);
bool n00bb_native_dependencies_add_stored(n00bb_native_dependencies_t *report,
    core_string_t owner, uint64_t native_key, const uint8_t *manifest,
    size_t manifest_bytes);
void n00bb_native_dependencies_note_fresh(n00bb_native_dependencies_t *report,
    core_string_t owner, uint64_t native_key, const void *object,
    size_t object_bytes, core_target_object_format_t format,
    core_buffer_t *manifest);
void n00bb_native_dependencies_note(n00bb_native_dependencies_t *report,
    core_string_t owner, uint64_t native_key, const void *object,
    size_t object_bytes, core_target_object_format_t format,
    core_buffer_t *manifest);
void n00bb_native_dependencies_finish(n00bb_native_dependencies_t *report);
bool n00bb_native_dependencies_reuse(n00bb_native_dependencies_t *report,
    core_string_t root, const uint8_t *root_manifest,
    size_t root_manifest_bytes);
void n00bb_native_dependencies_resolve(n00bb_native_dependencies_t *report,
    n00bb_cache_module_object_t *objects, size_t object_count);
bool n00bb_native_dependencies_adopt(n00bb_native_dependencies_t *report,
    n00bb_cache_t *cache, core_link_unit_t *link,
    n00bb_link_analysis_t *analysis, core_target_object_format_t format,
    core_list_t(n00bb_cache_module_object_t) *adopted);
void n00bb_native_dependencies_unresolved(n00bb_native_dependencies_t *report,
    core_list_t(core_string_t) *symbols);
uint64_t n00bb_native_object_key(uint64_t semantic, core_string_t module,
    const void *object, size_t object_bytes, const void *abi, size_t abi_bytes,
    const void *mutators, size_t mutators_bytes);
bool n00bb_native_dependencies_validate(const uint8_t *manifest,
    size_t manifest_bytes, const void *object, size_t object_bytes,
    core_target_object_format_t format);
bool n00bb_native_dependencies_covers(const uint8_t *manifest,
    size_t manifest_bytes, const core_string_t *symbols, size_t count);
core_list_t(core_string_t) n00bb_native_dependencies_exports(
    const uint8_t *manifest, size_t manifest_bytes);
core_list_t(core_string_t) n00bb_native_dependencies_definitions(
    const uint8_t *manifest, size_t manifest_bytes);

#endif
