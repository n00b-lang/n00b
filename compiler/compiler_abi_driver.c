#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>


#include "driver.h"
#include "diagnostics.h"
#include "compiler_cli.h"
#include "compiler_embed.h"
#include "config.h"
#include "compiler_tu.h"
#include "compiler_link.h"
#include "compiler_lower.h"
#include "compiler_phases.h"
#include "compiler_abi_driver.h"
#include "builtin_abi.h"
#include "compiler_cache.h"
#include "static_eval_internal.h"
#include "compiler_ffi.h"
#include "cached_body.h"
#include "qualified_names.h"
#include "compiler_object_io.h"
#include "abi_emit.h"
#include "abi_type_rows.h"
#include "compiler_axioms.h"
#include "abi_link.h"
#include "abi_semantics.h"
#include "global_metadata.h"
#include "llvm_backend.h"
#include "lib/os.h"
#include "lib/process.h"
#include "native_frame_maps.h"
#include "native_dependencies.h"
#include "n00b-abi-v1.h"
#include "compiler_native_roots.h"
#include "lower/lower_internal.h"
#include "lib/alloc.h"
#include "lib/buffer.h"
#include "lib/dict.h"
#include "lib/list.h"
#include "lib/link_unit.h"
#include "lib/indexed_table.h"
#include "lib/target.h"
#include "lib/object_section.h"
#include "diag/diagnostics.h"
#include "parse/commander.h"
#include "parse/tree.h"
#include "ir/ir.h"
#include "th/environment.h"

static bool
n00bb_link_abi_artifact(core_link_unit_t *link,
                        n00bb_link_analysis_t *analysis,
                        const core_target_desc_t *target,
                        bool final_image,
                        uint8_t **out_object, size_t *out_object_bytes,
                        core_diagnostics_t *diagnostics);

typedef struct {
    n00bb_abi_packed_tables_t packed;
    n00bb_abi_index_table_t index_table;
    uint8_t *object;
    size_t object_bytes;
} n00bb_abi_artifact_t;

static core_string_t
view_text(n00bb_abi_string_view_t view)
{
    return core_string_borrow((const char *)view.bytes, view.length);
}

static char *
temporary_object_argument(const void *bytes, size_t length)
{
    core_string_t path = n00bb_write_temporary_object(bytes, length);
    char *argument = core_string_to_cstr(path);
    core_free(path.data);
    return argument;
}

static core_string_t
qualified_function_name(core_string_t module, core_string_t function)
{
    core_buffer_t *name = core_buffer_empty();
    core_buffer_append_string(name, module);
    core_buffer_putc(name, '.');
    core_buffer_append_string(name, function);
    return core_buffer_take_string(name);
}

static bool
n00bb_linked_global_bindings(const n00bb_abi_object_view_t *view,
                             const n00bb_link_analysis_t *analysis,
                             core_translation_unit_t *const *units,
                             size_t unit_count,
                             n00bb_llvm_global_binding_t **out,
                             size_t *out_count,
                             core_diagnostics_t *diagnostics)
{
    const n00bb_abi_directory_entry_t *table = n00bb_abi_object_table(
        view, N00B_ABI_TABLE_STORAGE);
    if (!table || !out || !out_count) return false;
    size_t capacity = 0;
    for (size_t i = 0; i < unit_count; i++) {
        n00bb_tu_state_t *state = tu_state(units[i]);
        if (!state || !state->ir_module
            || ir_global_count(state->ir_module) > SIZE_MAX - capacity)
            return false;
        capacity += ir_global_count(state->ir_module);
        ir_module_t *cached = state->interface_module
            ? interface_body_module(analysis, units[i]->module.identifier)
            : nullptr;
        if (cached) capacity += ir_global_count(cached);
    }
    n00bb_llvm_global_binding_t *bindings = calloc(capacity ? capacity : 1,
                                                    sizeof(*bindings));
    if (!bindings) return false;
    size_t count = 0;
    bool valid = true;
    for (uint32_t i = 1; valid && i < table->record_count; i++) {
        const n00b_abi_storage_v1 *storage = n00bb_abi_object_row(view,
            N00B_ABI_TABLE_STORAGE, i);
        if (!storage || !storage->symbol_index) continue;
        const n00b_abi_symbol_v1 *symbol = n00bb_abi_object_row(view,
            N00B_ABI_TABLE_SYMBOL, storage->symbol_index);
        const n00b_abi_module_v1 *module = n00bb_abi_object_row(view,
            N00B_ABI_TABLE_MODULE, storage->module_index);
        const n00b_abi_native_binding_v1 *native = symbol
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_NATIVE_BINDING,
                                   symbol->native_binding_index) : nullptr;
        n00bb_abi_string_view_t module_name = {0}, symbol_name = {0};
        n00bb_abi_string_view_t native_name = {0};
        valid = symbol && module && native
            && n00bb_abi_object_string(view, &module->full_path,
                                       &module_name)
            && n00bb_abi_object_string(view, &symbol->name, &symbol_name)
            && n00bb_abi_object_string(view, &native->native_name,
                                       &native_name);
        if (!valid) break;
        ir_global_t *matched = nullptr;
        for (size_t u = 0; valid && !matched && u < 2 * unit_count; u++) {
            n00bb_tu_state_t *unit_state = tu_state(units[u % unit_count]);
            ir_module_t *runtime = u < unit_count ? unit_state->ir_module
                : unit_state->interface_module
                    ? interface_body_module(analysis,
                        units[u % unit_count]->module.identifier)
                    : nullptr;
            if (!runtime) continue;
            if (!core_string_eq(ir_module_name(runtime),
                                view_text(module_name)))
                continue;
            for (size_t g = 0; g < ir_global_count(runtime); g++) {
                ir_global_t *global = ir_global_at(runtime, g);
                core_string_t global_name = global->name;
                bool simple = core_string_eq(global_name,
                                             view_text(symbol_name));
                bool qualified = global_name.u8_bytes == module_name.length + 1
                        + symbol_name.length
                    && core_string_starts_with(global_name,
                                               view_text(module_name))
                    && global_name.data[module_name.length] == '.'
                    && core_string_ends_with(global_name,
                                             view_text(symbol_name));
                if (!simple && !qualified) continue;
                if (matched) { valid = false; break; }
                matched = global;
            }
        }
        if (valid && !matched)
            n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
                "matching linked globals to their storage",
                "linked storage row %u has no IR global for `%.*s.%.*s`",
                i, (int)module_name.length, module_name.bytes,
                (int)symbol_name.length, symbol_name.bytes);
        valid = valid && matched && count < capacity;
        for (size_t j = 0; valid && j < count; j++)
            if (bindings[j].global == matched) valid = false;
        if (!valid) break;
        size_t prefix = view->format == CORE_TARGET_OBJECT_MACH_O ? 1 : 0;
        valid = native_name.length > prefix
            && (!prefix || native_name.bytes[0] == '_');
        if (!valid) break;
        core_string_t name = core_string_from_raw(
            (const char *)native_name.bytes + prefix,
            (int64_t)(native_name.length - prefix));
        valid = name.data != nullptr;
        if (valid) bindings[count++] = (n00bb_llvm_global_binding_t){
            .global = matched, .native_name = name,
            .storage_key = n00b_abi_storage_key(module_name.bytes,
                module_name.length, symbol_name.bytes, symbol_name.length),
        };
    }
    for (size_t u = 0; valid && u < unit_count; u++) {
        ir_module_t *runtime = tu_state(units[u])->ir_module;
        for (size_t g = 0; valid && g < ir_global_count(runtime); g++) {
            ir_global_t *global = ir_global_at(runtime, g);
            if (global->is_extern
                || ir_global_storage_duration(global)
                    == IR_STORAGE_DURATION_THREAD) continue;
            bool found = false;
            for (size_t j = 0; j < count; j++)
                if (bindings[j].global == global) { found = true; break; }
            if (!found)
                n00bb_internal_error(diagnostics, nullptr,
                    (core_diag_location_t){},
                    "matching linked globals to their storage",
                    "runtime global `%.*s.%.*s` has no linked storage row",
                    (int)ir_module_name(runtime).u8_bytes,
                    ir_module_name(runtime).data,
                    (int)global->name.u8_bytes, global->name.data);
            valid = found;
        }
    }
    if (!valid) {
        for (size_t i = 0; i < count; i++)
            core_free(bindings[i].native_name.data);
        free(bindings);
        return false;
    }
    *out = bindings;
    *out_count = count;
    return true;
}

static ir_func_t *
linked_instance(const core_list_t(n00bb_specialization_t) *specializations,
                core_string_t module_name, core_string_t function_name)
{
    if (!n00bb_specialization_module(module_name)) return nullptr;
    for (size_t s = 0; s < specializations->len; s++) {
        ir_func_t *instance = specializations->data[s].instance;
        if (instance && instance->n_blocks
            && core_string_eq(ir_module_name(instance->owner), module_name)
            && core_string_eq(instance->name, function_name))
            return instance;
    }
    return nullptr;
}

static bool
runtime_function_type_matches(n00bb_tu_state_t *state,
                              ir_func_t *candidate, ir_func_t *body,
                              uint64_t typehash)
{
    th_ctx *types = state && state->ir_module
        ? ir_module_types(state->ir_module) : nullptr;
    if (!types || !candidate || !body || !body->type) return false;
    uint64_t body_hash = th_hash(types, body->type);
    if (body_hash == typehash) return true;
    core_list_t(parse_scope_ptr_t) scopes =
        link_declaration_scopes(state, CORE_STRING_STATIC(""));
    bool matches = false;
    for (size_t s = 0; !matches && s < scopes.len; s++)
        for (parse_sym_entry_t *symbol = scopes.data[s]->first_in_scope;
             symbol; symbol = symbol->next_in_scope) {
            if (symbol->kind != PARSE_SYM_FUNCTION || !symbol->type
                || th_hash(types, symbol->type) != typehash
                || th_hash(types, th_func_collect_rest(types, symbol->type))
                    != body_hash) continue;
            ir_func_t *declared = link_ir_function_for_symbol(
                state->link_analysis, symbol);
            ir_annot_t *cached = declared
                ? ir_annot_get(&declared->annots,
                    CORE_STRING_STATIC("n00bb.cached_body")) : nullptr;
            if (declared == candidate || declared == body
                || (cached && cached->kind == IR_ANNOT_VALUE && cached->v
                    && cached->v->kind == IR_VAL_FUNC
                    && cached->v->owner == body)) matches = true;
            if (matches) break;
        }
    core_list_free(scopes);
    return matches;
}

static ir_func_t *
unique_runtime_function(core_translation_unit_t *const *units,
                        size_t unit_count, core_string_t module,
                        core_string_t root, uint64_t typehash,
                        bool skip_specialized, bool *ambiguous)
{
    ir_func_t *matched = nullptr;
    *ambiguous = false;
    for (size_t u = 0; u < unit_count; u++) {
        n00bb_tu_state_t *state = tu_state(units[u]);
        ir_module_t *runtime = state ? state->ir_module : nullptr;
        if (!runtime || !core_string_eq(ir_module_name(runtime), module))
            continue;
        for (size_t f = 0; f < ir_func_count(runtime); f++) {
            ir_func_t *candidate = ir_func_at(runtime, f);
            ir_func_t *body = n00bb_cached_body(candidate);
            if (!body->n_blocks
                || (skip_specialized
                    && core_string_find(candidate->name,
                                        CORE_STRING_STATIC("$spec$")) >= 0)
                || !n00bb_names_function(root, candidate->name)
                || !runtime_function_type_matches(state, candidate, body,
                                                  typehash))
                continue;
            if (matched) {
                *ambiguous = true;
                return nullptr;
            }
            matched = candidate;
        }
    }
    return matched;
}

static void *
n00bb_binding_rows(const n00bb_abi_object_view_t *view, uint32_t kind,
                   size_t size, bool have_out, uint32_t *records)
{
    const n00bb_abi_directory_entry_t *table = n00bb_abi_object_table(view,
                                                                      kind);
    if (!table || !have_out) return nullptr;
    *records = table->record_count;
    return calloc(*records ? *records : 1, size);
}

static bool
n00bb_linked_function_indices(const n00bb_abi_object_view_t *view,
                              core_translation_unit_t *const *units,
                              size_t unit_count,
                              const core_list_t(n00bb_specialization_t)
                                  *specializations,
                              n00bb_llvm_function_binding_t **out,
                              size_t *out_count)
{
    uint32_t records = 0;
    n00bb_llvm_function_binding_t *bindings = n00bb_binding_rows(view,
        N00B_ABI_TABLE_FUNCTION, sizeof(*bindings), out && out_count,
        &records);
    if (!bindings) return false;
    size_t count = 0;
    for (uint32_t i = 1; i < records; i++) {
        const n00b_abi_function_v1 *function = n00bb_abi_object_row(view,
            N00B_ABI_TABLE_FUNCTION, i);
        const n00b_abi_symbol_v1 *symbol = function
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_SYMBOL,
                                   function->symbol_index) : nullptr;
        const n00b_abi_module_v1 *module = function
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_MODULE,
                                   function->module_index) : nullptr;
        const n00b_abi_type_v1 *signature = symbol
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_TYPE,
                                   symbol->type_index) : nullptr;
        n00bb_abi_string_view_t module_name = {0}, function_name = {0};
        if (!module
            || !n00bb_abi_object_string(view, &module->full_path,
                                         &module_name)
            || !n00bb_abi_object_string(view, &function->name,
                                         &function_name)) continue;
        if (!function->symbol_index) {
            ir_func_t *instance = linked_instance(specializations,
                view_text(module_name), view_text(function_name));
            if (instance) bindings[count++] = (n00bb_llvm_function_binding_t){
                .function = instance, .index = i,
            };
            continue;
        }
        if (!signature) continue;
        bool ambiguous = false;
        ir_func_t *matched = unique_runtime_function(units, unit_count,
            view_text(module_name), view_text(function_name),
            signature->typehash, true, &ambiguous);
        if (ambiguous) { free(bindings); return false; }
        if (matched) bindings[count++] = (n00bb_llvm_function_binding_t){
            .function = matched, .index = i,
        };
    }
    *out = bindings;
    *out_count = count;
    return true;
}

static ir_func_t *
n00bb_finalizer_instance(const core_list_t(n00bb_specialization_t)
                             *specializations,
                         ir_func_t *generic, uint64_t typehash)
{
    ir_func_t *body = n00bb_cached_body(generic);
    for (size_t i = 0; specializations && i < specializations->len; i++) {
        const n00bb_specialization_t *entry = &specializations->data[i];
        ir_func_t *instance = entry->instance;
        const th_param *self = instance && (entry->generic == body
                || entry->generic == generic)
            ? th_func_param(instance->type, 0) : nullptr;
        th_type *referent = self ? th_ind_referent(th_resolve(self->type))
                                 : nullptr;
        if (referent && th_hash(ir_module_types(instance->owner), referent)
                == typehash) return instance;
    }
    return nullptr;
}

static bool
n00bb_bind_boxed_hooks(const core_list_t(n00bb_boxed_finalizer_t) *hooks,
                       const n00bb_llvm_type_index_t *type_indices,
                       size_t type_index_count,
                       n00bb_llvm_finalizer_binding_t **out,
                       size_t *out_count)
{
    if (!hooks->len) return true;
    *out = calloc(hooks->len, sizeof(**out));
    if (!*out) return false;
    for (size_t t = 1; t < type_index_count && *out_count < hooks->len; t++)
        for (size_t b = 0; b < hooks->len; b++)
            if (type_indices[t].typehash == hooks->data[b].typehash) {
                (*out)[(*out_count)++] = (n00bb_llvm_finalizer_binding_t){
                    .type_index = (uint32_t)t,
                    .function = hooks->data[b].function,
                };
                break;
            }
    return true;
}

static uint32_t
n00bb_first_component_index(const n00bb_abi_object_view_t *view,
                            const n00b_abi_type_v1 *type, uint32_t kind)
{
    const uint32_t *index = type->components.count
        ? n00bb_abi_object_row(view, N00B_ABI_TABLE_U32_STREAM,
                               type->components.first) : nullptr;
    const n00b_abi_type_v1 *component = index && *index
        ? n00bb_abi_object_row(view, N00B_ABI_TABLE_TYPE, *index) : nullptr;
    return component && component->kind == kind ? *index : 0;
}

static uint32_t
n00bb_object_fields_index(const n00bb_abi_object_view_t *view,
                          const n00b_abi_type_v1 *type)
{
    if (type->kind != N00B_ABI_TYPE_OBJECT) return 0;
    uint32_t reference = n00bb_first_component_index(view, type,
                                                     N00B_ABI_TYPE_REFERENCE);
    const n00b_abi_type_v1 *row = reference
        ? n00bb_abi_object_row(view, N00B_ABI_TABLE_TYPE, reference)
        : nullptr;
    return row ? n00bb_first_component_index(view, row, N00B_ABI_TYPE_RECORD)
               : 0;
}

static bool
n00bb_linked_finalizers(const n00bb_abi_object_view_t *view,
                        core_translation_unit_t *const *units,
                        size_t unit_count,
                        const core_list_t(n00bb_specialization_t)
                            *specializations,
                        n00bb_llvm_finalizer_binding_t **out,
                        size_t *out_count)
{
    uint32_t records = 0;
    n00bb_llvm_finalizer_binding_t *bindings = n00bb_binding_rows(view,
        N00B_ABI_TABLE_TYPE, sizeof(*bindings), out && out_count, &records);
    if (!bindings) return false;
    size_t count = 0;
    bool valid = true;
    for (uint32_t i = 1; valid && i < records; i++) {
        const n00b_abi_type_v1 *type = n00bb_abi_object_row(view,
            N00B_ABI_TABLE_TYPE, i);
        if (!type) { valid = false; break; }
        if (!type->finalizer_function_index
            || type->kind == N00B_ABI_TYPE_RECORD) continue;
        const n00b_abi_function_v1 *function = n00bb_abi_object_row(view,
            N00B_ABI_TABLE_FUNCTION, type->finalizer_function_index);
        const n00b_abi_symbol_v1 *symbol = function
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_SYMBOL,
                                   function->symbol_index) : nullptr;
        const n00b_abi_module_v1 *module = function
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_MODULE,
                                   function->module_index) : nullptr;
        const n00b_abi_type_v1 *signature = symbol
            ? n00bb_abi_object_row(view, N00B_ABI_TABLE_TYPE,
                                   symbol->type_index) : nullptr;
        n00bb_abi_string_view_t module_name = {0}, function_name = {0};
        valid = signature && module
            && n00bb_abi_object_string(view, &module->full_path,
                                         &module_name)
            && n00bb_abi_object_string(view, &function->name,
                                         &function_name);
        bool ambiguous = false;
        ir_func_t *matched = valid ? unique_runtime_function(units, unit_count,
            view_text(module_name),
            n00bb_function_root(view_text(function_name)),
            signature->typehash, false, &ambiguous) : nullptr;
        valid = valid && !ambiguous;
        if (valid && matched
            && !th_is_closed(ir_module_types(matched->owner), matched->type))
            matched = n00bb_finalizer_instance(specializations, matched,
                                               type->typehash);
        valid = valid && matched;
        if (valid) bindings[count++] = (n00bb_llvm_finalizer_binding_t){
            .type_index = i, .function = matched,
        };
        uint32_t fields = valid ? n00bb_object_fields_index(view, type) : 0;
        if (fields) bindings[count++] = (n00bb_llvm_finalizer_binding_t){
            .type_index = fields, .function = matched,
        };
    }
    if (valid) {
        *out = bindings;
        *out_count = count;
    } else free(bindings);
    return valid;
}

typedef struct {
    bool has_user_native_objects;
    n00bb_link_analysis_t *analysis;
} n00bb_storage_origin_context_t;

static bool
n00bb_native_unmanaged_parameter(const ir_value_t *parameter, void *context)
{
    const n00bb_storage_origin_context_t *origin = context;
    if (!parameter || parameter->kind != IR_VAL_PARAM
        || !parameter->owner || !parameter->owner->owner
        || !origin || origin->has_user_native_objects) return false;
    core_string_t module = ir_module_name(parameter->owner->owner);
    core_string_t function = parameter->owner->name;
    const n00bb_runtime_native_root_t *root = module.data && function.data
        ? n00bb_native_root_named(module, function) : nullptr;
    for (size_t j = 0; root && j < root->unmanaged_parameter_count; j++)
        if (root->unmanaged_parameters[j] == parameter->index) return true;
    return false;
}

static bool
n00bb_closed_callers(const ir_func_t *function, void *context)
{
    const n00bb_storage_origin_context_t *origin = context;
    core_translation_unit_t *unit = function && function->owner && origin
        ? n00bb_visibility_unit(origin->analysis, function->owner) : nullptr;
    if (!unit || origin->has_user_native_objects
        || unit != origin->analysis->units.data[0])
        return false;
    if (core_string_eq(function->name, CORE_STRING_STATIC("__finalize"))
        || core_string_starts_with(function->name,
                                   CORE_STRING_STATIC("__finalize#")))
        return false;
    core_string_t module = ir_module_name(function->owner);
    return !module.data || !n00bb_native_root_named(module, function->name);
}

static bool
n00bb_unmanaged_os_mapping(const ir_value_t *value, void *context)
{
    (void)context;
    if (!ir_value_has_external_writable_storage(value)
        || value->kind != IR_VAL_INSTR || !value->def
        || value->def->op != IR_OP_CALL
        || !value->def->n_operands) return false;
    const ir_value_t *callee = ir_operand_value(&value->def->operands[0]);
    if (!callee || callee->kind != IR_VAL_FUNC || !callee->owner
        || !callee->owner->owner
        || !core_string_eq(callee->owner->name,
                           CORE_STRING_STATIC("map_zeroed"))) return false;
    core_string_t module = ir_module_name(callee->owner->owner);
    return core_string_eq(module, CORE_STRING_STATIC("sys.internal.memory"))
        || core_string_eq(module, CORE_STRING_STATIC("sys.internal.os"));
}

static bool
n00bb_validate_executable_completeness(core_link_unit_t *link,
                                        n00bb_link_analysis_t *analysis,
                                        core_diagnostics_t *diagnostics)
{
    core_link_contribution_view_t contribution;
    static const core_string_t required[] = {
        CORE_STRING_STATIC("n00bb.semantic-ready"),
        CORE_STRING_STATIC("n00bb.bootstrap-pipeline-ran"),
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if (core_link_unit_require_contribution(link, (core_string_t){0},
                required[i], 1, &contribution))
            continue;
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "checking the program is ready to build",
            "the program is missing complete `%.*s` facts",
            (int)required[i].u8_bytes, required[i].data);
        return false;
    }

    for (size_t i = 0; i < analysis->emitted_functions.len; i++) {
        ir_func_t *function = analysis->emitted_functions.data[i];
        if (function && function->linkage == IR_LINK_EXTERN
            && !function->n_blocks) continue;
        bool valid = function && function->owner && function->type;
        const char *missing = valid ? nullptr : "IR function";
        for (uint32_t b = 0; valid && b < function->n_blocks; b++)
            if (!function->blocks[b]
                || !ir_block_terminator(function->blocks[b])) {
                valid = false;
                missing = "terminated control flow";
            }
        for (size_t d = 0; valid
             && d < core_link_unit_declaration_count(link); d++) {
            core_link_declaration_t *declaration =
                core_link_unit_declaration_at(link, d);
            if (core_link_declaration_binding(declaration,
                    CORE_STRING_STATIC("n00bb.ir.function")) != function)
                continue;
            n00bb_link_payload_t *facts = core_link_declaration_binding(
                declaration,
                CORE_STRING_STATIC("n00bb.semantic.declaration-facts"));
            valid = facts && facts->facts_complete;
            if (!valid) missing = "declaration facts";
            break;
        }
        if (valid) continue;
        core_string_t owner_name = function && function->owner
            ? ir_module_name(function->owner)
            : CORE_STRING_STATIC("<unknown>");
        core_string_t function_name = function && function->name.data
            ? function->name : CORE_STRING_STATIC("<unknown>");
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "checking the program is ready to build",
            "incomplete %s for reachable function `%.*s.%.*s`",
            missing ? missing : "facts",
            (int)owner_name.u8_bytes, owner_name.data,
            (int)function_name.u8_bytes, function_name.data);
        return false;
    }
    return true;
}

static char *
n00bb_flag_argument(const char *prefix, core_string_t value)
{
    core_buffer_t argument = {0};
    core_buffer_printf(&argument, "%s%.*s", prefix, (int)value.u8_bytes,
                       value.data);
    char *native = core_string_to_cstr(core_buffer_string(&argument));
    core_buffer_release(&argument);
    return native;
}

static core_string_t
debug_bundle(core_string_t executable)
{
    core_buffer_t bundle = {0};
    core_buffer_append_string(&bundle, executable);
    core_buffer_puts(&bundle, ".dSYM");
    core_string_t path = core_string_dup(core_buffer_string(&bundle));
    core_buffer_release(&bundle);
    return path;
}

static char *
debug_bundle_path(core_string_t executable)
{
    core_string_t bundle = debug_bundle(executable);
    char *path = core_string_to_cstr(bundle);
    core_free(bundle.data);
    return path;
}

core_list_decl(uint64_t);

typedef struct {
    n00bb_link_analysis_t *analysis;
    core_link_unit_t *link;
    parse_cmdr_result_t *args;
    bool debug_enabled;
    bool native_cpu;
    bool lto;
    ir_storage_origin_t *storage_origin;
    const n00bb_llvm_callback_bindings_t *callback_bindings;
    const n00bb_llvm_type_index_t *type_indices;
    size_t type_index_count;
    const n00bb_llvm_function_binding_t *function_indices;
    size_t function_index_count;
    const n00bb_llvm_global_binding_t *global_bindings;
    size_t global_binding_count;
    n00bb_native_frames_t *native_frames;
    core_diagnostics_t *diagnostics;
    core_list_t(n00bb_cache_module_object_t) *kept;
    ir_func_t *const *native_functions;
    size_t native_function_count;
    const n00bb_llvm_cached_facts_t *mutator_decisions;
    n00bb_native_dependencies_t *dependencies;
    core_list_t(uint64_t) *native_plan_keys;
    size_t *native_root_plan_index;
} module_emission_t;

typedef struct {
    const core_string_t *initializers;
    size_t initializer_count;
    size_t metadata_bytes;
    const n00bb_llvm_finalizer_binding_t *finalizers;
    size_t finalizer_count;
    const n00bb_llvm_finalizer_binding_t *boxed_addresses;
    size_t boxed_address_count;
    const n00bb_llvm_finalizer_binding_t *boxed_mutable_addresses;
    size_t boxed_mutable_address_count;
} module_entry_t;

typedef struct {
    ir_module_t *module;
    const n00bb_abi_artifact_t *artifact;
    char **object_path;
    core_buffer_t *bitcode;
    const uint8_t *cached;
    size_t cached_bytes;
    const uint8_t *stored_dependencies;
    size_t stored_dependencies_bytes;
    core_list_t(n00bb_ir_func_ptr_t) reachable;
    n00bb_llvm_backend_t *backend;
    core_buffer_t object;
    core_buffer_t dependencies;
    core_diagnostics_t *diagnostics;
    double seconds;
    uint64_t native_key;
    uint64_t native_plan_key;
    uint64_t native_semantic;
    bool needs_native;
    bool linked_indices;
    bool ok;
    bool done;
} module_object_t;

core_list_decl(module_object_t);

static uint64_t
native_plan_object_key(core_string_t module, uint64_t content_hash)
{
    core_buffer_t input = {0};
    core_buffer_puts(&input, "n00b.native.plan-object.v1");
    core_put_text(&input, module);
    core_put_u64(&input, content_hash);
    uint64_t key = core_xxh3_64bits_raw(input.data, input.byte_len);
    core_buffer_release(&input);
    return key;
}

static double
monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static bool
begin_module_object(const module_emission_t *emission, module_object_t *item,
                    core_diagnostics_t *module_diagnostics,
                    const module_entry_t *entry)
{
    n00bb_link_analysis_t *analysis = emission->analysis;
    const n00bb_abi_artifact_t *artifact = item->artifact;
    double started = monotonic_seconds();
    n00bb_llvm_backend_t *backend = n00bb_llvm_backend_prepare(item->module,
        emission->debug_enabled, emission->native_cpu,
        analysis->target.enabled_features, module_diagnostics);
    item->backend = backend;
    if (!backend) return item->ok = false;
    n00bb_llvm_backend_bind_summaries(backend,
        n00bb_closed_module(analysis, item->module, false)
            ? analysis->summaries : analysis->library_summaries);
    n00bb_llvm_backend_bind_mutator_decisions(backend,
                                              emission->mutator_decisions);
    core_string_t table_symbol = artifact && !item->linked_indices
        ? artifact->index_table.symbol : (core_string_t){};
    if (table_symbol.u8_bytes && table_symbol.data[0] == '_'
        && analysis->target.object_format == CORE_TARGET_OBJECT_MACH_O)
        table_symbol = core_string_slice(table_symbol, 1,
                                         table_symbol.u8_bytes - 1);
    n00bb_llvm_index_table_t index_table = {
        .symbol = table_symbol,
        .type_hashes = artifact ? artifact->index_table.type_hashes : nullptr,
        .type_count = artifact ? artifact->index_table.type_count : 0,
        .functions = artifact ? artifact->index_table.functions : nullptr,
        .function_count = artifact
            ? artifact->index_table.function_count : 0,
    };
    bool ok = (!table_symbol.data
            || n00bb_llvm_backend_bind_index_table(backend, &index_table))
        && n00bb_llvm_backend_bind_reachable_functions(backend,
            item->reachable.data ? item->reachable.data
                                 : emission->native_functions,
            item->reachable.data ? item->reachable.len
                                 : emission->native_function_count,
            emission->callback_bindings)
        && n00bb_llvm_backend_bind_cached_functions(backend,
            analysis->cached_functions.data, analysis->cached_functions.len)
        && n00bb_llvm_backend_bind_storage_origin(backend,
            emission->storage_origin);
    if (ok && !parse_cmdr_flag_present(emission->args,
            CORE_STRING_STATIC("--gc-conservative-stacks")))
        ok = n00bb_llvm_backend_enable_frame_maps(backend);
    if (n00bb_setting_bool(N00BB_KEY_BUILD_PANIC_TRAP))
        n00bb_llvm_backend_enable_panic_trap(backend);
    ok = ok && n00bb_llvm_backend_bind_type_indices(backend,
            emission->type_indices, emission->type_index_count)
        && n00bb_llvm_backend_bind_function_indices(backend,
            emission->function_indices, emission->function_index_count)
        && n00bb_llvm_backend_bind_globals(backend,
            emission->global_bindings, emission->global_binding_count)
        && (!entry || (n00bb_llvm_backend_bind_finalizers(backend,
                entry->finalizers, entry->finalizer_count)
            && n00bb_llvm_backend_bind_boxed_addresses(backend,
                entry->boxed_addresses, entry->boxed_address_count,
                entry->boxed_mutable_addresses,
                entry->boxed_mutable_address_count)));
    const core_string_t *initializers = entry ? entry->initializers : nullptr;
    size_t initializer_count = entry ? entry->initializer_count : 0;
    size_t metadata_bytes = entry ? entry->metadata_bytes : 0;
    if (ok && emission->lto)
        ok = n00bb_llvm_backend_emit_linkable_bitcode(backend, initializers,
            initializer_count, metadata_bytes, &item->object,
            emission->diagnostics);
    else if (ok) {
        ok = n00bb_llvm_backend_prepare_object(backend, initializers,
            initializer_count, metadata_bytes, emission->diagnostics);
        item->needs_native = ok;
    }
    item->seconds += monotonic_seconds() - started;
    return item->ok = ok;
}

static void
finish_module_object(module_object_t *item)
{
    double started = monotonic_seconds();
    item->diagnostics = core_diagnostics_new();
    item->ok = item->diagnostics
        && n00bb_llvm_backend_finish_object(item->backend, &item->object,
                                            item->diagnostics);
    item->seconds += monotonic_seconds() - started;
}

typedef struct {
    module_object_t *items;
    size_t published;
    size_t next;
    bool closed;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t *threads;
    size_t thread_count;
} native_pipeline_t;

static void
finish_if_needed(module_object_t *item)
{
    if (item->needs_native && item->ok) finish_module_object(item);
}

static void *
native_worker(void *opaque)
{
    native_pipeline_t *pipeline = opaque;
    pthread_mutex_lock(&pipeline->lock);
    for (;;) {
        while (pipeline->next >= pipeline->published && !pipeline->closed)
            pthread_cond_wait(&pipeline->changed, &pipeline->lock);
        if (pipeline->next >= pipeline->published) break;
        module_object_t *item = &pipeline->items[pipeline->next++];
        pthread_mutex_unlock(&pipeline->lock);
        finish_if_needed(item);
        pthread_mutex_lock(&pipeline->lock);
        item->done = true;
        pthread_cond_broadcast(&pipeline->changed);
    }
    pthread_mutex_unlock(&pipeline->lock);
    return nullptr;
}

static void
native_pipeline_start(native_pipeline_t *pipeline, module_object_t *items,
                      size_t workers)
{
    *pipeline = (native_pipeline_t){.items = items};
    pthread_mutex_init(&pipeline->lock, nullptr);
    pthread_cond_init(&pipeline->changed, nullptr);
    pipeline->threads = core_alloc_array(pthread_t, workers);
    while (pipeline->thread_count < workers
           && n00bb_start_worker(&pipeline->threads[pipeline->thread_count],
                                 native_worker, pipeline))
        pipeline->thread_count++;
}

static void
native_pipeline_publish(native_pipeline_t *pipeline, module_object_t *item)
{
    if (!pipeline->thread_count) {
        finish_if_needed(item);
        item->done = true;
    }
    pthread_mutex_lock(&pipeline->lock);
    pipeline->published++;
    pthread_cond_broadcast(&pipeline->changed);
    pthread_mutex_unlock(&pipeline->lock);
}

static void
native_pipeline_wait(native_pipeline_t *pipeline, module_object_t *item)
{
    pthread_mutex_lock(&pipeline->lock);
    while (!item->done)
        pthread_cond_wait(&pipeline->changed, &pipeline->lock);
    pthread_mutex_unlock(&pipeline->lock);
}

static void
native_pipeline_stop(native_pipeline_t *pipeline)
{
    pthread_mutex_lock(&pipeline->lock);
    pipeline->closed = true;
    pthread_cond_broadcast(&pipeline->changed);
    pthread_mutex_unlock(&pipeline->lock);
    for (size_t i = 0; i < pipeline->thread_count; i++)
        pthread_join(pipeline->threads[i], nullptr);
    core_free(pipeline->threads);
    pthread_cond_destroy(&pipeline->changed);
    pthread_mutex_destroy(&pipeline->lock);
}

static bool
complete_module_object(const module_emission_t *emission,
                       module_object_t *item)
{
    if (item->cached && emission->lto) {
        core_buffer_append(item->bitcode, (const char *)item->cached,
                           item->cached_bytes);
        return true;
    }
    if (item->cached) {
        bool ok = n00bb_native_dependencies_add_stored(emission->dependencies,
            ir_module_name(item->module), item->native_key,
            item->stored_dependencies, item->stored_dependencies_bytes);
        if (ok) ok = n00bb_native_frames_add(emission->native_frames,
                                             item->cached, item->cached_bytes);
        if (ok) *item->object_path = temporary_object_argument(item->cached,
                                                               item->cached_bytes);
        return ok && *item->object_path;
    }
    bool ok = item->ok;
    if (item->diagnostics) {
        ok = core_diagnostics_merge(emission->diagnostics, item->diagnostics)
            && ok;
        core_diagnostics_free(item->diagnostics);
        item->diagnostics = nullptr;
    }
    core_string_t entries = n00bb_llvm_backend_mutator_entries(item->backend);
    size_t mutators_bytes = entries.u8_bytes;
    uint8_t *mutators = malloc(mutators_bytes ? mutators_bytes : 1);
    if (mutators && mutators_bytes)
        memcpy(mutators, entries.data, mutators_bytes);
    if (!emission->lto) {
        item->native_semantic = n00bb_cache_native_identity(
            emission->analysis->cache, emission->link, emission->analysis,
            ir_module_name(item->module));
        item->native_key = n00bb_native_object_key(item->native_semantic,
            ir_module_name(item->module), item->object.data,
            item->object.byte_len,
            item->artifact ? item->artifact->object : nullptr,
            item->artifact ? item->artifact->object_bytes : 0,
            entries.data, entries.u8_bytes);
        n00bb_cache_module_object_t content = {
            .object = (const uint8_t *)item->object.data,
            .object_bytes = item->object.byte_len,
            .abi = item->artifact ? item->artifact->object : nullptr,
            .abi_bytes = item->artifact ? item->artifact->object_bytes : 0,
            .mutators = (const uint8_t *)entries.data,
            .mutators_bytes = entries.u8_bytes,
        };
        item->native_plan_key = native_plan_object_key(
            ir_module_name(item->module), n00bb_cache_content_hash(&content));
    }
    n00bb_llvm_backend_free(item->backend);
    item->backend = nullptr;
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE)) {
        core_string_t name = ir_module_name(item->module);
        fprintf(stderr, "PROFILE module-object %.3f %.*s\n", item->seconds,
            (int)name.u8_bytes, name.data);
    }
    core_buffer_t object = item->object;
    item->object = (core_buffer_t){0};
    if (ok && !emission->lto)
        n00bb_native_dependencies_note_fresh(emission->dependencies,
            ir_module_name(item->module), item->native_key,
            object.data, object.byte_len,
            emission->analysis->target.object_format, &item->dependencies);
    if (ok && emission->kept && item->artifact && mutators) {
        uint8_t *copy = malloc(object.byte_len ? object.byte_len : 1);
        if (copy) {
            if (object.byte_len) memcpy(copy, object.data, object.byte_len);
            core_list_push(*emission->kept, ((n00bb_cache_module_object_t){
                .module = ir_module_name(item->module),
                .object = copy, .object_bytes = object.byte_len,
                .abi = item->artifact->object,
                .abi_bytes = item->artifact->object_bytes,
                .mutators = mutators, .mutators_bytes = mutators_bytes,
                .dependencies = (const uint8_t *)item->dependencies.data,
                .dependencies_bytes = item->dependencies.byte_len,
                .native_key = item->native_key,
                .native_semantic = item->native_semantic,
            }));
            item->dependencies = (core_buffer_t){0};
            mutators = nullptr;
        }
    }
    free(mutators);
    if (ok && emission->lto) {
        *item->bitcode = object;
        return true;
    }
    if (ok) ok = n00bb_native_frames_add(emission->native_frames,
        object.data, object.byte_len);
    if (ok) *item->object_path = temporary_object_argument(object.data,
        object.byte_len);
    core_buffer_release(&object);
    return ok && *item->object_path;
}

static void
release_module_object(module_object_t *item)
{
    n00bb_llvm_backend_free(item->backend);
    core_diagnostics_free(item->diagnostics);
    core_buffer_release(&item->object);
    core_buffer_release(&item->dependencies);
    if (item->reachable.data) core_list_free(item->reachable);
    *item = (module_object_t){0};
}

typedef struct {
    const module_emission_t *emission;
    native_pipeline_t pipeline;
    module_object_t *items;
    size_t prepared;
    size_t completed;
    size_t window;
    bool ok;
} module_emitter_t;

static void
module_emitter_start(module_emitter_t *emitter,
                     const module_emission_t *emission, size_t capacity,
                     size_t workers)
{
    *emitter = (module_emitter_t){
        .emission = emission,
        .items = core_alloc_array(module_object_t, capacity),
        .window = 6 * workers,
        .ok = true,
    };
    native_pipeline_start(&emitter->pipeline, emitter->items, workers);
}

static module_object_t *
module_emitter_slot(module_emitter_t *emitter)
{
    return &emitter->items[emitter->prepared];
}

static void
module_emitter_complete_one(module_emitter_t *emitter)
{
    module_object_t *item = &emitter->items[emitter->completed++];
    native_pipeline_wait(&emitter->pipeline, item);
    if (emitter->ok)
        emitter->ok = complete_module_object(emitter->emission, item);
    if (emitter->ok && !emitter->emission->lto
        && emitter->emission->native_plan_keys) {
        if (emitter->emission->native_root_plan_index
            && core_string_eq(ir_module_name(item->module),
                core_link_unit_root(emitter->emission->link,
                                    0)->module.identifier))
            *emitter->emission->native_root_plan_index =
                emitter->emission->native_plan_keys->len;
        core_list_push(*emitter->emission->native_plan_keys,
                       item->native_plan_key);
    }
    release_module_object(item);
}

static void
module_emitter_publish(module_emitter_t *emitter)
{
    native_pipeline_publish(&emitter->pipeline,
                            &emitter->items[emitter->prepared++]);
    while (emitter->prepared - emitter->completed > emitter->window)
        module_emitter_complete_one(emitter);
}

static bool
module_emitter_finish(module_emitter_t *emitter)
{
    while (emitter->completed < emitter->prepared)
        module_emitter_complete_one(emitter);
    native_pipeline_stop(&emitter->pipeline);
    core_free(emitter->items);
    return emitter->ok;
}

typedef struct {
    char *output;
    size_t output_length;
    char *staging;
    bool device;
} output_plan_t;

static void
report_output_failure(core_diagnostics_t *diagnostics, const char *output,
                      int failure)
{
    core_string_t path = core_string_from_cstr(output);
    core_string_t directory = core_os_path_parent(path);
    if (failure == ENOENT || failure == ENOTDIR)
        n00bb_report(diagnostics, nullptr, N00B_DIAG_OUTPUT_NOT_WRITABLE,
            (core_diag_location_t){}, N00B_TEXT_CANNOT_WRITE_THE_DIRECTORY_DOES,
            N00BB_ARGS(ARG_NATIVE(output), ARG_TEXT(directory)));
    else if (failure == EISDIR) {
        n00bb_report(diagnostics, nullptr, N00B_DIAG_OUTPUT_NOT_WRITABLE,
            (core_diag_location_t){}, N00B_TEXT_CANNOT_WRITE_THE_EXECUTABLE_TO,
            N00BB_ARGS(ARG_NATIVE(output)));
        n00bb_report_help(diagnostics, N00B_TEXT_NAME_THE_EXECUTABLE_FILE_WITH,
            N00BB_NO_ARGS);
    }
    else if (failure == EACCES || failure == EPERM || failure == EROFS)
        n00bb_report(diagnostics, nullptr, N00B_DIAG_OUTPUT_NOT_WRITABLE,
            (core_diag_location_t){}, N00B_TEXT_CANNOT_WRITE_IN,
            N00BB_ARGS(ARG_NATIVE(output), ARG_ERRNO(failure),
                       ARG_TEXT(directory)));
    else
        n00bb_report(diagnostics, nullptr, N00B_DIAG_OUTPUT_NOT_WRITABLE,
            (core_diag_location_t){}, N00B_TEXT_CANNOT_WRITE,
            N00BB_ARGS(ARG_NATIVE(output), ARG_ERRNO(failure)));
    core_free(directory.data);
    core_free(path.data);
}

static bool
prepare_output(parse_cmdr_result_t *args, output_plan_t *plan,
               core_diagnostics_t *diagnostics)
{
    core_string_t requested = parse_cmdr_flag_str(args,
        CORE_STRING_STATIC("--output"));
    core_string_t name = requested.data ? core_string_dup(requested)
        : n00bb_default_output_name(parse_cmdr_arg_str(args, 0));
    *plan = (output_plan_t){
        .output = core_string_to_cstr(name),
        .output_length = name.u8_bytes,
    };
    core_free(name.data);
    struct stat info;
    if (!stat(plan->output, &info)) {
        if (S_ISDIR(info.st_mode)) {
            report_output_failure(diagnostics, plan->output, EISDIR);
            core_free(plan->output);
            return false;
        }
        plan->device = !S_ISREG(info.st_mode);
    }
    core_buffer_t staging = {0};
    if (plan->device) {
        core_string_t temporary = core_os_temp_root();
        core_buffer_printf(&staging, "%.*s/n00bb-link-",
                           (int)temporary.u8_bytes, temporary.data);
        core_free(temporary.data);
    }
    else core_buffer_printf(&staging, "%s.", plan->output);
    core_string_t made = {};
    int fd = core_os_make_unique_file(core_buffer_string(&staging), &made);
    core_buffer_release(&staging);
    plan->staging = fd >= 0 ? core_string_to_cstr(made) : nullptr;
    core_free(made.data);
    if (fd < 0) {
        report_output_failure(diagnostics, plan->output, errno);
        core_free(plan->staging);
        core_free(plan->output);
        *plan = (output_plan_t){0};
        return false;
    }
    close(fd);
    unlink(plan->staging);
    return true;
}

static bool
copy_to_device(const char *from, const char *to)
{
    int source = open(from, O_RDONLY);
    int target = source >= 0 ? open(to, O_WRONLY) : -1;
    bool ok = source >= 0 && target >= 0;
    char chunk[65536];
    ssize_t got = 0;
    while (ok && (got = read(source, chunk, sizeof chunk)) > 0)
        ok = write(target, chunk, (size_t)got) == got;
    ok = ok && got == 0;
    int failure = errno;
    if (source >= 0) close(source);
    if (target >= 0) close(target);
    errno = failure;
    return ok;
}

static bool
finish_output(output_plan_t *plan, core_diagnostics_t *diagnostics)
{
    core_string_t staging = core_string_from_cstr(plan->staging);
    core_string_t output = core_string_borrow(plan->output,
                                              plan->output_length);
    bool ok = plan->device ? copy_to_device(plan->staging, plan->output)
                           : core_os_rename_replace(staging, output);
    core_free(staging.data);
    if (!ok) report_output_failure(diagnostics, plan->output,
                                   errno ? errno : EIO);
    return ok;
}

static void
release_output(output_plan_t *plan)
{
    if (plan->staging) unlink(plan->staging);
    core_free(plan->staging);
    plan->staging = nullptr;
}

typedef struct {
    char **arguments;
    char **objects;
    size_t object_count;
    const char *staging;
    const char *output;
    bool mach_o;
} link_report_t;

static void
replace_all(core_buffer_t *text, core_string_t needle,
            core_string_t replacement)
{
    if (!needle.u8_bytes || !text->byte_len) return;
    core_buffer_t result = {0};
    core_string_t rest = core_buffer_string(text);
    for (;;) {
        int64_t at = core_string_find(rest, needle);
        if (at < 0) break;
        core_buffer_append(&result, rest.data, (size_t)at);
        core_buffer_append_string(&result, replacement);
        rest = core_string_slice(rest, (size_t)at + needle.u8_bytes,
                                 rest.u8_bytes - (size_t)at - needle.u8_bytes);
    }
    core_buffer_append_string(&result, rest);
    core_buffer_release(text);
    *text = result;
}

static void
hide_generated_paths(const link_report_t *report, core_buffer_t *text)
{
    core_string_t generated = CORE_STRING_STATIC("<generated object>");
    for (size_t i = 0; i < report->object_count; i++) {
        if (!report->objects[i]) continue;
        core_string_t path = core_string_from_cstr(report->objects[i]);
        replace_all(text, path, generated);
        int64_t slash = core_string_rfind_byte(path, '/');
        if (slash >= 0)
            replace_all(text, core_string_slice(path, (size_t)slash + 1,
                path.u8_bytes - (size_t)slash - 1), generated);
        core_free(path.data);
    }
    core_string_t staging = core_string_from_cstr(report->staging);
    core_string_t output = core_string_from_cstr(report->output);
    replace_all(text, staging, output);
    core_free(output.data);
    core_free(staging.data);
}

static bool
generated_object(const link_report_t *report, const char *argument)
{
    for (size_t i = 0; i < report->object_count; i++)
        if (report->objects[i] == argument) return true;
    return false;
}

static void
format_link_command(const link_report_t *report, core_buffer_t *out)
{
    size_t generated = 0;
    for (size_t i = 0; report->arguments[i]; i++)
        generated += generated_object(report, report->arguments[i]);
    bool shown_generated = false;
    for (size_t i = 0; report->arguments[i]; i++) {
        const char *argument = report->arguments[i];
        if (generated_object(report, argument)) {
            if (shown_generated) continue;
            shown_generated = true;
            core_buffer_printf(out, " <%zu generated object%s>", generated,
                               generated == 1 ? "" : "s");
            continue;
        }
        if (argument == report->staging) argument = report->output;
        core_string_t text = core_string_from_cstr(argument);
        bool quote = core_string_find_byte(text, ' ') >= 0;
        core_buffer_printf(out, "%s%s%.*s%s", i ? " " : "", quote ? "'" : "",
                           (int)text.u8_bytes, text.data, quote ? "'" : "");
        core_free(text.data);
    }
}

core_list_decl(core_string_t);

static void
add_symbol(core_list_t(core_string_t) *symbols, core_string_t symbol)
{
    for (size_t i = 0; i < symbols->len; i++)
        if (core_string_eq(symbols->data[i], symbol)) return;
    core_list_push(*symbols, core_string_dup(symbol));
}

static core_string_t
between(core_string_t line, core_string_t opener, char closer)
{
    int64_t start = core_string_find(line, opener);
    if (start < 0) return (core_string_t){0};
    core_string_t rest = core_string_slice(line,
        (size_t)start + opener.u8_bytes,
        line.u8_bytes - (size_t)start - opener.u8_bytes);
    int64_t end = closer ? core_string_find_byte(rest, closer)
                         : (int64_t)rest.u8_bytes;
    return end > 0 ? core_string_slice(rest, 0, (size_t)end)
                   : (core_string_t){0};
}

static core_list_t(core_string_t)
undefined_symbols(core_string_t text)
{
    core_list_t(core_string_t) symbols = core_list_new(core_string_t);
    bool mach_o_section = false;
    size_t at = 0;
    while (at < text.u8_bytes) {
        size_t end = at;
        while (end < text.u8_bytes && text.data[end] != '\n') end++;
        size_t stop = end > at && text.data[end - 1] == '\r' ? end - 1 : end;
        core_string_t line = core_string_slice(text, at, stop - at);
        at = end + 1;
        if (core_string_starts_with(line,
                CORE_STRING_STATIC("Undefined symbols for architecture"))) {
            mach_o_section = true;
            continue;
        }
        core_string_t symbol = {0};
        if (mach_o_section
            && core_string_find(line, CORE_STRING_STATIC("referenced from"))
                   >= 0)
            symbol = between(line, CORE_STRING_STATIC("\""), '"');
        if (!symbol.u8_bytes)
            symbol = between(line, CORE_STRING_STATIC("undefined symbol: "),
                             0);
        if (!symbol.u8_bytes)
            symbol = between(line,
                             CORE_STRING_STATIC("undefined reference to `"),
                             '\'');
        if (symbol.u8_bytes) add_symbol(&symbols, symbol);
    }
    return symbols;
}

static void
report_undefined_symbol(core_diagnostics_t *diagnostics,
                        const link_report_t *report, core_string_t symbol)
{
    core_string_t c_name = report->mach_o && symbol.u8_bytes > 1
            && symbol.data[0] == '_'
        ? core_string_slice(symbol, 1, symbol.u8_bytes - 1) : symbol;
    n00bb_ffi_symbol_t declared;
    if (n00bb_ffi_declared_symbol(c_name, &declared)) {
        n00bb_report(diagnostics, declared.unit,
            N00B_DIAG_UNDEFINED_NATIVE_SYMBOL,
            (core_diag_location_t){declared.line, declared.column,
                                   declared.line, declared.column, true},
                                   N00B_TEXT_IS_DECLARED_IN_AN_FFI,
            N00BB_ARGS(ARG_TEXT(declared.name), ARG_TEXT(c_name)));
        n00bb_report_label(diagnostics, N00B_TEXT_DECLARED_HERE, N00BB_NO_ARGS);
    }
    else
        n00bb_report(diagnostics, nullptr, N00B_DIAG_UNDEFINED_NATIVE_SYMBOL,
            (core_diag_location_t){}, N00B_TEXT_NOTHING_LINKED_INTO_THE_PROGRAM,
            N00BB_ARGS(ARG_TEXT(c_name)));
}

static void
report_link_failure(core_diagnostics_t *diagnostics,
                    const link_report_t *report, core_process_status_t status,
                    core_buffer_t *output)
{
    hide_generated_paths(report, output);
    core_buffer_t command = {0};
    format_link_command(report, &command);
    core_list_t(core_string_t) symbols =
        undefined_symbols(core_buffer_string(output));
    if (symbols.len && status.exited) {
        for (size_t i = 0; i < symbols.len; i++)
            report_undefined_symbol(diagnostics, report, symbols.data[i]);
        n00bb_report_help(diagnostics, N00B_TEXT_NAME_THE_DEFINING_LIBRARY,
                          N00BB_ARGS(ARG_NUMBER(symbols.len)));
    }
    else {
        if (!status.exited)
            n00bb_report(diagnostics, nullptr, N00B_DIAG_LINK_FAILED,
                (core_diag_location_t){}, N00B_TEXT_THE_LINKER_WAS_STOPPED_BY,
                N00BB_ARGS(ARG_NATIVE(report->arguments[0]),
                    ARG_NUMBER(status.code),
                ARG_NATIVE(core_process_signal_name(status.code))));
        else
            n00bb_report(diagnostics, nullptr, N00B_DIAG_LINK_FAILED,
                (core_diag_location_t){}, N00B_TEXT_THE_LINKER_FAILED_WITH_EXIT,
                N00BB_ARGS(ARG_NATIVE(report->arguments[0]),
                           ARG_NUMBER(status.code)));
        core_string_t text = core_buffer_string(output);
        size_t at = 0;
        size_t shown = 0;
        while (at < text.u8_bytes && shown < 20) {
            size_t end = at;
            while (end < text.u8_bytes && text.data[end] != '\n') end++;
            core_string_t line = core_string_slice(text, at, end - at);
            at = end + 1;
            if (!line.u8_bytes) continue;
            n00bb_report_note(diagnostics, N00B_TEXT_LINKER,
                N00BB_ARGS(ARG_TEXT(line)));
            shown++;
        }
    }
    n00bb_report_note(diagnostics, N00B_TEXT_LINK_COMMAND,
        N00BB_ARGS(ARG_TEXT(core_buffer_string(&command))));
    for (size_t i = 0; i < symbols.len; i++) core_free(symbols.data[i].data);
    core_list_free(symbols);
    core_buffer_release(&command);
}

static void
report_link_warnings(core_diagnostics_t *diagnostics, core_string_t text)
{
    static const core_string_t marker = CORE_STRING_STATIC("warning: ");
    bool open = false;
    size_t at = 0;
    while (at < text.u8_bytes) {
        size_t end = at;
        while (end < text.u8_bytes && text.data[end] != '\n') end++;
        core_string_t line = core_string_slice(text, at, end - at);
        at = end + 1;
        if (!line.u8_bytes) continue;
        int64_t warning = core_string_find(line, marker);
        if (warning < 0 && open) {
            n00bb_report_note(diagnostics, N00B_TEXT_LINKER,
                N00BB_ARGS(ARG_TEXT(line)));
            continue;
        }
        core_string_t message = warning < 0 ? line
            : core_string_slice(line, (size_t)warning + marker.u8_bytes,
                  line.u8_bytes - (size_t)warning - marker.u8_bytes);
        open = n00bb_report(diagnostics, nullptr, N00B_DIAG_LINKER_WARNING,
            (core_diag_location_t){}, N00B_TEXT_THE_LINKER_WARNS,
            N00BB_ARGS(ARG_TEXT(message)));
    }
}

enum { LINKER_COMMAND_LIMIT = 16384 };

static core_string_t
linker_response_file(char *const *arguments)
{
    size_t length = 0;
    for (size_t i = 0; arguments[i]; i++)
        for (const char *c = arguments[i]; ; c++) {
            length++;
            if (!*c) break;
        }
    if (length <= LINKER_COMMAND_LIMIT) return (core_string_t){0};
    core_buffer_t text = {0};
    for (size_t i = 1; arguments[i]; i++) {
        core_buffer_putc(&text, '"');
        for (const char *c = arguments[i]; *c; c++) {
            if (*c == '"' || *c == '\\') core_buffer_putc(&text, '\\');
            core_buffer_putc(&text, *c);
        }
        core_buffer_puts(&text, "\"\n");
    }
    core_string_t path = n00bb_write_temporary_object(text.data,
                                                      text.byte_len);
    core_buffer_release(&text);
    return path;
}

static bool
run_linker(const link_report_t *report, core_diagnostics_t *diagnostics)
{
    core_buffer_t output = {0};
    core_buffer_t errors = {0};
    core_process_status_t status = {0};
    core_string_t response = linker_response_file(report->arguments);
    core_buffer_t file_argument = {0};
    char *short_arguments[3] = {report->arguments[0], nullptr, nullptr};
    if (response.data) {
        core_buffer_putc(&file_argument, '@');
        core_buffer_append_string(&file_argument, response);
        short_arguments[1] = file_argument.data;
    }
    int launched = core_process_capture(
        response.data ? short_arguments : report->arguments, nullptr, 0,
        &output, &errors, &status);
    if (response.data) core_os_remove_file(response);
    core_free(response.data);
    core_buffer_release(&file_argument);
    if (launched) {
        core_buffer_release(&output);
        core_buffer_release(&errors);
        n00bb_report(diagnostics, nullptr, N00B_DIAG_LINKER_START_FAILED,
            (core_diag_location_t){}, N00B_TEXT_CANNOT_START_THE_LINKER,
            N00BB_ARGS(ARG_NATIVE(report->arguments[0]), ARG_ERRNO(launched)));
        n00bb_report_help(diagnostics, N00B_TEXT_INSTALL_LLVM_OR_SET_N00B,
            N00BB_NO_ARGS);
        return false;
    }
    bool ok = status.exited && status.code == 0;
    if (errors.byte_len) core_buffer_append(&output, errors.data,
                                            errors.byte_len);
    core_buffer_release(&errors);
    if (ok && output.byte_len) {
        hide_generated_paths(report, &output);
        report_link_warnings(diagnostics, core_buffer_string(&output));
    }
    else if (!ok) report_link_failure(diagnostics, report, status, &output);
    core_buffer_release(&output);
    return ok;
}

typedef struct {
    n00bb_link_analysis_t *analysis;
    parse_cmdr_result_t *args;
    const n00bb_native_inputs_t *native;
    char **objects;
    size_t object_slots;
    const char *linker;
    char *target_flag;
    char *archive;
    core_buffer_t *lto_modules;
    size_t lto_module_count;
    bool debug_enabled;
    bool native_cpu;
    bool precise_stacks;
    n00bb_native_inputs_t runtime_native;
} program_link_t;

static bool
shim_object(const n00bb_native_inputs_t *native, n00bb_link_analysis_t *analysis,
            bool debug_enabled, bool native_cpu, char **out,
            core_diagnostics_t *diagnostics)
{
    *out = nullptr;
    if (!native->bitcode_count) return true;
    n00bb_llvm_bitcode_input_t *inputs = calloc(native->bitcode_count,
                                                sizeof(*inputs));
    bool ok = inputs != nullptr;
    for (size_t i = 0; ok && i < native->bitcode_count; i++)
        inputs[i] = (n00bb_llvm_bitcode_input_t){
            .data = native->bitcode[i].data,
            .length = native->bitcode[i].byte_len,
        };
    core_buffer_t object = {0};
    if (ok) ok = n00bb_llvm_backend_link_bitcode(inputs,
        native->bitcode_count, debug_enabled, native_cpu,
        analysis->target.enabled_features, false, &object, diagnostics);
    if (ok) *out = temporary_object_argument(object.data, object.byte_len);
    ok = ok && *out;
    core_buffer_release(&object);
    free(inputs);
    return ok;
}

static bool
link_program(const program_link_t *program, char *extra_object,
             char *staging, char *output, core_diagnostics_t *diagnostics)
{
    const n00bb_native_inputs_t *native = program->native;
    int32_t extra_count = parse_cmdr_flag_value_count(program->args,
        CORE_STRING_STATIC("--link-object"));
    size_t extra_used = 0;
    size_t object_count = extra_object ? 1 : 0;
    for (size_t i = 0; i < program->object_slots; i++)
        if (program->objects[i]) object_count++;
    size_t native_flags = native->archive_count
        + native->search_path_count + native->library_count
        + 2 * native->framework_count;
    char **arguments = calloc(object_count + (size_t)extra_count
                                  + native_flags
                                  + N00BB_SYSTEM_LIBRARY_LIMIT + 10,
                              sizeof(*arguments));
    char **native_arguments = native_flags
        ? calloc(native_flags, sizeof(*native_arguments)) : nullptr;
    bool ok = arguments != nullptr && (!native_flags || native_arguments);
    size_t native_used = 0;
    for (size_t i = 0; ok && i < native->archive_count; i++)
        native_arguments[native_used++] = n00bb_flag_argument("",
            native->archives[i]);
    for (size_t i = 0; ok && i < native->search_path_count; i++)
        native_arguments[native_used++] = n00bb_flag_argument("-L",
            native->search_paths[i]);
    for (size_t i = 0; ok && i < native->library_count; i++)
        if (!core_string_eq(native->libraries[i], CORE_STRING_STATIC("c")))
            native_arguments[native_used++] = n00bb_flag_argument("-l",
                native->libraries[i]);
    for (size_t i = 0; ok && i < native->framework_count; i++) {
        native_arguments[native_used++] = core_string_to_cstr(
            CORE_STRING_STATIC("-framework"));
        native_arguments[native_used++] = n00bb_flag_argument("",
            native->frameworks[i]);
    }
    for (size_t i = 0; ok && i < native_used; i++)
        if (!native_arguments[i]) ok = false;
    size_t next = 1;
    if (ok) {
        arguments[0] = (char *)program->linker;
        if (program->target_flag) {
            arguments[next++] = program->target_flag;
            arguments[next++] = "-fuse-ld=lld";
        }
        for (size_t i = 0; i < program->object_slots; i++)
            if (program->objects[i]) arguments[next++] = program->objects[i];
        if (extra_object) arguments[next++] = extra_object;
        for (int32_t i = 0; ok && i < extra_count; i++) {
            char *object = core_string_to_cstr(parse_cmdr_flag_str_at(
                program->args, CORE_STRING_STATIC("--link-object"), i));
            if (!object) ok = false;
            else arguments[next + extra_used++] = object;
        }
    }
    if (ok) {
        n00bb_link_analysis_t *analysis = program->analysis;
        size_t tail = next + extra_used;
        arguments[tail++] = program->archive;
        for (size_t i = 0; i < native_used; i++)
            arguments[tail++] = native_arguments[i];
        for (const char *const *library =
                 n00bb_system_libraries(&analysis->target,
                     n00bb_links_libc(&analysis->target,
                         program->native->libraries,
                         program->native->library_count));
             *library; library++)
            arguments[tail++] = (char *)*library;
        if (analysis->target.object_format == CORE_TARGET_OBJECT_COFF)
            arguments[tail++] = "-Wl,--stack,8388608";
        arguments[tail++] = "-o";
        arguments[tail] = staging;
        link_report_t report = {
            .arguments = arguments,
            .objects = program->objects,
            .object_count = program->object_slots,
            .staging = staging,
            .output = output,
            .mach_o = analysis->target.object_format
                == CORE_TARGET_OBJECT_MACH_O,
        };
        ok = run_linker(&report, diagnostics);
    }
    for (size_t i = 0; i < extra_used; i++)
        core_free(arguments[next + i]);
    for (size_t i = 0; i < native_used; i++)
        core_free(native_arguments[i]);
    free(native_arguments);
    free(arguments);
    return ok;
}

static bool
lto_link(const program_link_t *program, bool runtime, char **objects,
         core_diagnostics_t *diagnostics)
{
    const n00bb_native_inputs_t *native = program->native;
    size_t modules = program->lto_module_count + (runtime ? 1 : 0);
    size_t count = modules + native->bitcode_count;
    n00bb_llvm_bitcode_input_t *inputs = calloc(count ? count : 1,
                                                sizeof(*inputs));
    if (!inputs) return false;
    for (size_t i = 0; i < modules; i++)
        inputs[i] = (n00bb_llvm_bitcode_input_t){
            .data = program->lto_modules[i].data,
            .length = program->lto_modules[i].byte_len,
            .native_support = i == program->lto_module_count,
        };
    for (size_t i = 0; i < native->bitcode_count; i++)
        inputs[modules + i] = (n00bb_llvm_bitcode_input_t){
            .data = native->bitcode[i].data,
            .length = native->bitcode[i].byte_len,
        };
    core_buffer_t object = {0};
    bool ok = n00bb_llvm_backend_link_bitcode(inputs, count,
        program->debug_enabled, program->native_cpu,
        program->analysis->target.enabled_features, program->precise_stacks,
        &object, diagnostics);
    free(inputs);
    n00bb_native_frames_t *frames = ok
        ? n00bb_native_frames_new(program->analysis->target.object_format)
        : nullptr;
    uint8_t *frame_object = nullptr;
    size_t frame_object_bytes = 0;
    ok = frames && n00bb_native_frames_add(frames, object.data,
                                           object.byte_len)
        && n00bb_native_frames_emit(frames, &program->analysis->target,
                                    &frame_object, &frame_object_bytes);
    size_t frames_slot = program->object_slots - 3;
    if (ok) {
        objects[0] = temporary_object_argument(object.data, object.byte_len);
        objects[frames_slot] = temporary_object_argument(frame_object,
                                                         frame_object_bytes);
        ok = objects[0] && objects[frames_slot];
    }
    if (frames) n00bb_native_frames_free(frames);
    core_free(frame_object);
    core_buffer_release(&object);
    return ok;
}


static bool
native_cached_module(const n00bb_link_analysis_t *analysis,
                     core_string_t module,
                     n00bb_cache_module_object_t *cached)
{
    return n00bb_cache_module_object(analysis->cache, module, cached);
}

static void
native_item_from_cache(module_object_t *item,
                       const n00bb_cache_module_object_t *cached,
                       n00bb_link_analysis_t *analysis,
                       core_link_unit_t *link)
{
    item->cached = cached->object;
    item->cached_bytes = cached->object_bytes;
    item->native_semantic = n00bb_cache_native_identity(
        analysis->cache, link, analysis, ir_module_name(item->module));
    item->native_key = n00bb_native_object_key(item->native_semantic,
        ir_module_name(item->module), cached->object, cached->object_bytes,
        cached->abi, cached->abi_bytes, cached->mutators,
        cached->mutators_bytes);
    uint64_t content_hash = cached->content_hash
        ? cached->content_hash : n00bb_cache_content_hash(cached);
    item->native_plan_key = native_plan_object_key(
        ir_module_name(item->module), content_hash);
    item->stored_dependencies = cached->dependencies;
    item->stored_dependencies_bytes = cached->dependencies_bytes;
    item->ok = true;
}

static void
cached_mutator_decisions(core_link_unit_t *link,
                         n00bb_link_analysis_t *analysis,
                         core_translation_unit_t *const *order, size_t count,
                         n00bb_llvm_cached_facts_t *facts)
{
    core_dict_init(&facts->decisions, nullptr, nullptr);
    core_dict_init(&facts->definitions, nullptr, nullptr);
    facts->allocators = core_list_new(n00bb_llvm_func_ptr_t);
    n00bb_cache_module_object_t cached = {0};
    for (size_t i = 0; i < count; i++) {
        n00bb_tu_state_t *state = tu_state(order[i]);
        for (size_t f = 0; state->ir_module
             && f < ir_func_count(state->ir_module); f++) {
            ir_func_t *body = n00bb_cached_body(ir_func_at(state->ir_module,
                                                           f));
            if (body && body->n_blocks && n00bb_axiom_function_has(body,
                    N00BB_AXIOM_MUTATOR_ALLOCATOR))
                core_list_push(facts->allocators, body);
        }
        if (!analysis->cache || !state->interface_module
            || !native_cached_module(analysis,
                   ir_module_name(state->ir_module), &cached))
            continue;
        n00bb_llvm_mutator_decisions_add(&facts->decisions, state->ir_module,
            core_string_borrow((const char *)cached.mutators,
                               cached.mutators_bytes));
        ir_module_t *body = cached.ir;
        for (size_t g = 0; body && g < ir_global_count(body); g++)
            if (!ir_global_at(body, g)->is_extern)
                core_dict_put(&facts->definitions,
                    ir_global_identity(ir_global_at(body, g)),
                    ir_global_at(body, g));
    }
    for (size_t i = 0; analysis->cache
         && i < analysis->specializations.len; i++) {
        const n00bb_specialization_t *item =
            &analysis->specializations.data[i];
        if (n00bb_cache_instance_object(analysis->cache, link, analysis,
                                        item, &cached))
            n00bb_llvm_mutator_decisions_add(&facts->decisions,
                item->instance->owner,
                core_string_borrow((const char *)cached.mutators,
                                   cached.mutators_bytes));
    }
}










static bool
native_cached_coverage(const n00bb_link_analysis_t *analysis,
                       core_string_t module,
                       const n00bb_cache_module_object_t *cached)
{
    core_list_t(core_string_t) symbols = core_list_new(core_string_t);
    for (size_t i = 0; i < analysis->emitted_functions.len
         + analysis->cached_functions.len; i++) {
        ir_func_t *function = i < analysis->emitted_functions.len
            ? analysis->emitted_functions.data[i]
            : analysis->cached_functions.data[
                i - analysis->emitted_functions.len];
        ir_func_t *body = ir_func_definition(function);
        if (!body || !body->n_blocks
            || !core_string_eq(ir_module_name(body->owner), module)) continue;
        core_buffer_t symbol = {0};
        core_buffer_append_string(&symbol, module);
        core_buffer_putc(&symbol, '.');
        core_buffer_append_string(&symbol, body->name);
        core_list_push(symbols, core_string_dup(core_buffer_string(&symbol)));
        core_buffer_release(&symbol);
    }
    bool valid = n00bb_native_dependencies_covers(cached->dependencies,
        cached->dependencies_bytes, symbols.data, symbols.len);
    for (size_t i = 0; i < symbols.len; i++) core_free(symbols.data[i].data);
    core_list_free(symbols);
    return valid;
}

static bool
native_cached_valid(const n00bb_cache_module_object_t *cached,
                    core_target_object_format_t format)
{
    if (cached->content_hash && cached->dependencies_hash)
        return n00bb_cache_content_hash(cached) == cached->content_hash
            && core_xxh3_64bits_raw(cached->dependencies,
                                    cached->dependencies_bytes)
                == cached->dependencies_hash;
    return n00bb_native_dependencies_validate(cached->dependencies,
        cached->dependencies_bytes, cached->object, cached->object_bytes,
        format);
}

static uint64_t
native_execution_plan_identity(const core_list_t(uint64_t) *keys,
    size_t expected, uint64_t abi_hash, size_t root_index)
{
    if (!abi_hash || keys->len != expected || root_index >= expected) return 0;
    core_buffer_t input = {0};
    core_buffer_puts(&input, "n00b.native.execution.v2");
    core_put_u64(&input, abi_hash);
    core_put_u64(&input, root_index);
    for (size_t i = 0; i < keys->len; i++) {
        if (i == root_index) continue;
        if (!keys->data[i]) {
            core_buffer_release(&input);
            return 0;
        }
        core_put_u64(&input, keys->data[i]);
    }
    uint64_t identity = core_xxh3_64bits_raw(input.data, input.byte_len);
    core_buffer_release(&input);
    return identity;
}

static bool
native_plan_restore(n00bb_cache_t *cache, uint64_t identity,
    core_target_object_format_t format,
    core_list_t(n00bb_cache_module_object_t) *adopted,
    uint8_t **root_manifest, size_t *root_manifest_bytes)
{
    uint64_t *keys = nullptr;
    size_t count = 0;
    bool ok = n00bb_cache_native_plan_load(cache, identity, &keys, &count,
        root_manifest, root_manifest_bytes);
    for (size_t i = 0; ok && i < count; i++) {
        n00bb_cache_module_object_t object = {0};
        ok = n00bb_cache_native_provider(cache, keys[i], &object)
            && native_cached_valid(&object, format);
        if (ok) core_list_push(*adopted, object);
    }
    core_free(keys);
    if (!ok) adopted->len = 0;
    return ok;
}

static bool
native_retry_preflight(n00bb_link_analysis_t *analysis)
{
    if (!analysis->final_program_emission) return true;
    bool expand = false;
    for (size_t i = 0; i < analysis->units.len; i++) {
        core_translation_unit_t *unit = analysis->units.data[i];
        n00bb_tu_state_t *state = tu_state(unit);
        if (!state || !state->interface_module) continue;
        n00bb_cache_module_object_t cached = {0};
        if (!native_cached_module(analysis, unit->module.identifier,
                                  &cached)) continue;
        bool valid = native_cached_valid(&cached,
                                         analysis->target.object_format)
            && native_cached_coverage(analysis, unit->module.identifier,
                                      &cached);
        if (valid) continue;
        expand = true;
        if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
            fprintf(stderr, "PROFILE native-coverage-retry %.*s\n",
                (int)unit->module.identifier.u8_bytes,
                unit->module.identifier.data);
        core_list_push(analysis->native_retry_modules,
                       unit->module.identifier);
    }
    if (!expand) return true;
    analysis->native_retry_expand = true;
    return false;
}

static void
native_retry_add(n00bb_link_analysis_t *analysis, core_string_t module)
{
    for (size_t i = 0; i < analysis->native_retry_modules.len; i++)
        if (core_string_eq(analysis->native_retry_modules.data[i], module))
            return;
    core_list_push(analysis->native_retry_modules, module);
}

static bool
native_retry_missing(n00bb_native_dependencies_t *dependencies,
                     n00bb_link_analysis_t *analysis)
{
    core_list_t(core_string_t) symbols = core_list_new(core_string_t);
    n00bb_native_dependencies_unresolved(dependencies, &symbols);
    bool unknown = false;
    for (size_t i = 0; i < symbols.len; i++) {
        core_string_t symbol = symbols.data[i];
        core_translation_unit_t *owner = nullptr;
        for (size_t u = 0; u < analysis->units.len; u++) {
            core_translation_unit_t *unit = analysis->units.data[u];
            core_string_t module = unit->module.identifier;
            if (symbol.u8_bytes <= module.u8_bytes
                || !core_string_starts_with(symbol, module)
                || symbol.data[module.u8_bytes] != '.') continue;
            if (!owner || module.u8_bytes > owner->module.identifier.u8_bytes)
                owner = unit;
        }
        if (!owner) {
            if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
                fprintf(stderr, "PROFILE native-unknown-provider %.*s\n",
                    (int)symbol.u8_bytes, symbol.data);
            unknown = true;
            continue;
        }
        n00bb_tu_state_t *state = tu_state(owner);
        if (state && state->interface_module) {
            if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
                fprintf(stderr, "PROFILE native-expansion-retry %.*s\n",
                    (int)owner->module.identifier.u8_bytes,
                    owner->module.identifier.data);
            native_retry_add(analysis, owner->module.identifier);
        }
    }
    if (unknown)
        for (size_t u = 0; u < analysis->units.len; u++) {
            core_translation_unit_t *unit = analysis->units.data[u];
            n00bb_tu_state_t *state = tu_state(unit);
            if (state && state->interface_module)
                native_retry_add(analysis, unit->module.identifier);
        }
    for (size_t i = 0; i < symbols.len; i++) core_free(symbols.data[i].data);
    core_list_free(symbols);
    analysis->native_retry_expand = analysis->native_retry_modules.len != 0;
    return analysis->native_retry_expand;
}

static bool
native_initializer_selected(const n00bb_link_analysis_t *analysis,
                            core_string_t module)
{
    if (!analysis->final_program_emission) return true;
    for (size_t i = 0; i < analysis->emitted_functions.len
         + analysis->cached_functions.len; i++) {
        ir_func_t *function = i < analysis->emitted_functions.len
            ? analysis->emitted_functions.data[i]
            : analysis->cached_functions.data[
                i - analysis->emitted_functions.len];
        ir_func_t *body = ir_func_definition(function);
        if (body && body->n_blocks
            && core_string_eq(ir_module_name(body->owner), module)
            && core_string_eq(body->name,
                CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME))) return true;
    }
    return false;
}

bool
n00bb_build_executable(core_link_unit_t *link, n00bb_link_analysis_t *analysis,
                       parse_cmdr_result_t *args, bool debug_enabled,
                       bool native_cpu,
                       const n00bb_native_inputs_t *native,
                       core_diagnostics_t *diagnostics)
{
    const n00bb_native_inputs_t no_native = {0};
    n00bb_native_dependencies_t *dependencies =
        n00bb_native_dependencies_new(
            (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE)
                || (analysis && analysis->cache))
                && !n00bb_setting_bool(N00BB_KEY_BUILD_LTO),
            n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE));
    if (!native) native = &no_native;
    core_list_t(core_translation_unit_ptr_t) order =
        core_list_new(core_translation_unit_ptr_t);
    bool ok = link && analysis
        && core_link_unit_root_count(link) == 1
        && analysis->initializer_order.len == analysis->units.len;
    for (size_t i = 0; ok && i < analysis->initializer_order.len; i++)
        core_list_push(order, analysis->initializer_order.data[i]);
    if (!ok) {
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "ordering module initializers",
            "runtime initializer order is unavailable");
        core_list_free(order);
        n00bb_native_dependencies_free(dependencies);
        return false;
    }
    if (!n00bb_validate_executable_completeness(link, analysis,
            diagnostics)) {
        core_list_free(order);
        n00bb_native_dependencies_free(dependencies);
        return false;
    }
    if (!native_retry_preflight(analysis)) {
        core_list_free(order);
        n00bb_native_dependencies_free(dependencies);
        return false;
    }
    output_plan_t plan = {0};
    if (!prepare_output(args, &plan, diagnostics)) {
        core_list_free(order);
        n00bb_native_dependencies_free(dependencies);
        return false;
    }
    size_t count = order.len;
    size_t modules = count + analysis->specializations.len;
    size_t object_slots = modules + 4;
    bool lto = n00bb_setting_bool(N00BB_KEY_BUILD_LTO);
    core_string_t *names = calloc(count + 1, sizeof(*names));
    char **objects = calloc(object_slots, sizeof(*objects));
    core_buffer_t *lto_modules = lto
        ? calloc(modules + 1, sizeof(*lto_modules)) : nullptr;
    ok = names && objects && (!lto || lto_modules);
    uint8_t *linked_abi = nullptr;
    size_t linked_abi_bytes = 0;
    uint64_t linked_abi_hash = 0;
    uint64_t native_plan_identity = 0;
    bool native_plan_reused = false;
    n00bb_llvm_type_index_t *type_indices = nullptr;
    size_t type_index_count = 0;
    n00bb_llvm_global_binding_t *global_bindings = nullptr;
    size_t global_binding_count = 0;
    n00bb_llvm_finalizer_binding_t *finalizers = nullptr;
    size_t finalizer_count = 0;
    n00bb_llvm_finalizer_binding_t *boxed_addresses = nullptr;
    size_t boxed_address_count = 0;
    n00bb_llvm_finalizer_binding_t *boxed_mutable_addresses = nullptr;
    size_t boxed_mutable_address_count = 0;
    n00bb_llvm_function_binding_t *function_indices = nullptr;
    size_t function_index_count = 0;
    const char *build_stage = "linking ABI metadata";
    double abi_started = n00bb_profile_seconds();
    if (ok) ok = n00bb_link_abi_artifact(link, analysis, &analysis->target,
        true, &linked_abi, &linked_abi_bytes, diagnostics);
    if (ok) linked_abi_hash = core_xxh3_64bits_raw(linked_abi,
                                                   linked_abi_bytes);
    if (ok) build_stage = "reading linked ABI metadata";
    if (ok) {
        const char *read_stage = "opening ABI object";
        n00bb_abi_object_view_t view = {0};
        ok = n00bb_abi_object_open(&analysis->target, linked_abi,
            linked_abi_bytes, &view);
        if (ok) {
            read_stage = "reading type rows";
            const n00bb_abi_directory_entry_t *table =
                n00bb_abi_object_table(&view, N00B_ABI_TABLE_TYPE);
            ok = table != nullptr;
            if (ok) {
                type_index_count = table->record_count;
                type_indices = calloc(type_index_count ? type_index_count : 1,
                    sizeof(*type_indices));
                ok = type_indices != nullptr;
            }
            for (uint32_t i = 0; ok && i < type_index_count; i++) {
                const n00b_abi_type_v1 *type = n00bb_abi_object_row(&view,
                    N00B_ABI_TABLE_TYPE, i);
                ok = type != nullptr;
                if (ok) type_indices[i] = (n00bb_llvm_type_index_t){
                    .typehash = type->typehash, .index = i,
                    .finalizable = type->finalizer_function_index != 0,
                    .array_type = type->kind == N00B_ABI_TYPE_ARRAY,
                };
            }
            if (ok) {
                read_stage = "matching global bindings";
                ok = n00bb_linked_global_bindings(&view, analysis,
                    order.data, count, &global_bindings,
                    &global_binding_count, diagnostics);
            }
            if (ok) {
                read_stage = "matching finalizers";
                ok = n00bb_linked_finalizers(&view, order.data, count,
                    &analysis->specializations, &finalizers,
                    &finalizer_count);
            }
            if (ok) {
                read_stage = "matching boxed hooks";
                ok = n00bb_bind_boxed_hooks(&analysis->boxed_hooks.addresses,
                        type_indices, type_index_count, &boxed_addresses,
                        &boxed_address_count)
                    && n00bb_bind_boxed_hooks(
                        &analysis->boxed_hooks.mutable_addresses,
                        type_indices, type_index_count,
                        &boxed_mutable_addresses,
                        &boxed_mutable_address_count);
            }
            if (ok) {
                read_stage = "matching function indices";
                ok = n00bb_linked_function_indices(&view, order.data,
                    count, &analysis->specializations, &function_indices,
                    &function_index_count);
            }
            n00bb_abi_object_close(&view);
        }
        if (!ok)
            n00bb_internal_error(diagnostics, nullptr,
                (core_diag_location_t){}, "reading the linked type table",
                "could not read the linked ABI type table while %s",
                read_stage);
    }
    core_object_section_t metadata = {0};
    if (ok) build_stage = "emitting native module objects";
    if (ok) ok = core_object_section_find(linked_abi, linked_abi_bytes,
        analysis->target.object_format,
        analysis->target.object_format == CORE_TARGET_OBJECT_MACH_O
            ? CORE_STRING_STATIC("__DATA_CONST") : (core_string_t){},
        analysis->target.object_format == CORE_TARGET_OBJECT_MACH_O
            ? CORE_STRING_STATIC("__n00b_meta")
            : analysis->target.object_format == CORE_TARGET_OBJECT_COFF
                ? CORE_STRING_STATIC(".n00b$M")
                : CORE_STRING_STATIC(".data.rel.ro.n00b_meta"),
        &metadata);
    if (ok) objects[modules] = temporary_object_argument(
        linked_abi, linked_abi_bytes);
    n00bb_native_dependencies_note(dependencies, CORE_STRING_STATIC("<abi>"),
        0, linked_abi, linked_abi_bytes, analysis->target.object_format,
        nullptr);
    ok = ok && objects[modules];
    core_free(linked_abi);
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE native-abi %.3f\n",
            n00bb_profile_seconds() - abi_started);
    size_t initializer_count = 0;
    double prepare_started = n00bb_profile_seconds();
    core_string_t initializer = CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME);
    for (size_t i = 0; ok && i < count; i++) {
        n00bb_tu_state_t *state = tu_state(order.data[i]);
        if (!state || !state->ir_module) {
            n00bb_internal_error(diagnostics, order.data[i],
                (core_diag_location_t){}, "emitting native code",
                "the module has no intermediate code to emit");
            ok = false;
            break;
        }
        if (state->interface_module && state->package_interface) continue;
        if (!ir_func_find(state->ir_module, initializer)
            || !native_initializer_selected(analysis,
                                            ir_module_name(state->ir_module)))
            continue;
        names[initializer_count] = qualified_function_name(
            ir_module_name(state->ir_module), initializer);
        ok = names[initializer_count++].data != nullptr;
    }
    n00bb_storage_origin_context_t origin_context = {
        .has_user_native_objects = parse_cmdr_flag_value_count(args,
            CORE_STRING_STATIC("--link-object")) != 0,
        .analysis = analysis,
    };
    core_list_t(n00bb_ir_func_ptr_t) native_functions =
        n00bb_program_functions(analysis);
    ir_storage_origin_t *storage_origin = ok
        ? ir_storage_origin_new(
            native_functions.data, native_functions.len,
            n00bb_unmanaged_os_mapping, n00bb_native_unmanaged_parameter,
            n00bb_closed_callers, false,
            &origin_context) : nullptr;
    if (ok && !storage_origin) {
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "emitting native code",
            "could not analyze native storage origins");
        ok = false;
    }
    n00bb_llvm_callback_bindings_t *callback_bindings = ok
        ? n00bb_llvm_callback_bindings_new(native_functions.data,
                                           native_functions.len)
        : nullptr;
    if (ok && !callback_bindings) ok = false;
    n00bb_native_frames_t *native_frames = ok
        ? n00bb_native_frames_new(analysis->target.object_format) : nullptr;
    if (ok && !native_frames) ok = false;
    core_list_t(n00bb_cache_module_object_t) kept =
        core_list_new(n00bb_cache_module_object_t);
    core_list_t(n00bb_cache_module_object_t) adopted =
        core_list_new(n00bb_cache_module_object_t);
    core_list_t(uint64_t) native_plan_keys = core_list_new(uint64_t);
    size_t native_root_plan_index = SIZE_MAX;
    n00bb_llvm_cached_facts_t mutator_decisions;
    cached_mutator_decisions(link, analysis, order.data, count,
                             &mutator_decisions);
    module_emission_t emission = {
        .kept = &kept,
        .mutator_decisions = &mutator_decisions,
        .analysis = analysis, .link = link, .args = args,
        .debug_enabled = debug_enabled, .native_cpu = native_cpu,
        .lto = lto,
        .storage_origin = storage_origin,
        .callback_bindings = callback_bindings,
        .type_indices = type_indices, .type_index_count = type_index_count,
        .function_indices = function_indices,
        .function_index_count = function_index_count,
        .global_bindings = global_bindings,
        .global_binding_count = global_binding_count,
        .native_frames = native_frames, .diagnostics = diagnostics,
        .dependencies = dependencies,
        .native_plan_keys = &native_plan_keys,
        .native_root_plan_index = &native_root_plan_index,
        .native_functions = native_functions.data,
        .native_function_count = native_functions.len,
    };
    int64_t requested_workers = n00bb_setting_int(
        N00BB_KEY_BUILD_JOBS);
    size_t native_workers = requested_workers > 0
        ? (size_t)requested_workers : 1;
    module_entry_t root_entry = {
        .initializers = names,
        .initializer_count = initializer_count,
        .metadata_bytes = metadata.size,
        .finalizers = finalizers, .finalizer_count = finalizer_count,
        .boxed_addresses = boxed_addresses,
        .boxed_address_count = boxed_address_count,
        .boxed_mutable_addresses = boxed_mutable_addresses,
        .boxed_mutable_address_count = boxed_mutable_address_count,
    };
    module_emitter_t emitter;
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE native-prepare %.3f\n",
            n00bb_profile_seconds() - prepare_started);
    double modules_started = n00bb_profile_seconds();
    module_emitter_start(&emitter, &emission,
                         count + analysis->specializations.len,
                         native_workers);
    for (size_t i = 0; ok && emitter.ok && i < count; i++) {
        core_link_artifact_view_t artifact_view = {0};
        const n00bb_abi_artifact_t *artifact =
            core_link_unit_require_artifact(link,
                order.data[i]->module.identifier,
                CORE_STRING_STATIC("n00bb.abi.object"), 1, &artifact_view)
            ? artifact_view.payload : nullptr;
        module_object_t *item = module_emitter_slot(&emitter);
        *item = (module_object_t){
            .module = tu_state(order.data[i])->ir_module,
            .artifact = artifact,
            .object_path = &objects[i],
            .bitcode = lto ? &lto_modules[i] : nullptr,
        };
        n00bb_cache_module_object_t cached = {0};
        bool interface = tu_state(order.data[i])->interface_module;
        if (interface && native_cached_module(analysis,
                ir_module_name(item->module), &cached)
            && (!analysis->final_program_emission || lto
                || n00bb_native_dependencies_validate(cached.dependencies,
                    cached.dependencies_bytes, cached.object,
                    cached.object_bytes, analysis->target.object_format))) {
            native_item_from_cache(item, &cached, analysis, link);
            module_emitter_publish(&emitter);
            continue;
        }
        ir_module_t *library = interface
            ? library_ir_module(analysis, ir_module_name(item->module))
            : nullptr;
        if (library) item->module = library;
        ok = begin_module_object(&emission, item,
            core_translation_unit_diagnostics(order.data[i]),
            order.data[i] == core_link_unit_root(link, 0)
                ? &root_entry : nullptr);
        module_emitter_publish(&emitter);
    }
    for (size_t i = 0; ok && emitter.ok
         && i < analysis->specializations.len; i++) {
        ir_module_t *module = analysis->specializations.data[i]
            .instance->owner;
        module_object_t *item = module_emitter_slot(&emitter);
        *item = (module_object_t){
            .module = module,
            .object_path = &objects[count + i],
            .bitcode = lto ? &lto_modules[count + i] : nullptr,
        };
        n00bb_cache_module_object_t cached = {0};
        if (n00bb_cache_instance_object(analysis->cache, link,
                analysis, &analysis->specializations.data[i], &cached)
            && (lto || native_cached_valid(&cached,
                                           analysis->target.object_format))) {
            native_item_from_cache(item, &cached, analysis, link);
        }
        else {
            core_link_artifact_view_t artifact_view = {0};
            ok = core_link_unit_require_artifact(link,
                    ir_module_name(module),
                    CORE_STRING_STATIC("n00bb.abi.object"), 1,
                    &artifact_view);
            item->artifact = ok ? artifact_view.payload : nullptr;
            ok = ok && begin_module_object(&emission, item, diagnostics,
                                           nullptr);
        }
        module_emitter_publish(&emitter);
    }
    bool emitted = module_emitter_finish(&emitter);
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE native-modules %.3f\n",
            n00bb_profile_seconds() - modules_started);
    ok = ok && emitted;
    double support_started = n00bb_profile_seconds();
    if (ok && !lto) {
        double resolve_started = n00bb_profile_seconds();
        native_plan_identity = analysis->final_program_emission
            ? native_execution_plan_identity(&native_plan_keys, modules,
                linked_abi_hash, native_root_plan_index) : 0;
        uint8_t *root_manifest = nullptr;
        size_t root_manifest_bytes = 0;
        if (native_plan_identity && native_plan_restore(analysis->cache,
                native_plan_identity, analysis->target.object_format,
                &adopted, &root_manifest, &root_manifest_bytes)) {
            native_plan_reused = n00bb_native_dependencies_reuse(dependencies,
                core_link_unit_root(link, 0)->module.identifier,
                root_manifest, root_manifest_bytes);
            if (!native_plan_reused) adopted.len = 0;
        }
        core_free(root_manifest);
        if (!native_plan_reused) {
            n00bb_native_dependencies_resolve(dependencies,
                                              kept.data, kept.len);
            bool complete = n00bb_native_dependencies_adopt(dependencies,
                analysis->cache, link, analysis,
                analysis->target.object_format, &adopted);
            if (!complete && native_retry_missing(dependencies, analysis))
                ok = false;
        }
        if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
            fprintf(stderr, "PROFILE native-resolve %.3f%s\n",
                n00bb_profile_seconds() - resolve_started,
                native_plan_reused ? " plan-reuse" : "");
        if (ok && adopted.len) {
            size_t previous_slots = object_slots;
            object_slots += adopted.len;
            char **grown = realloc(objects, object_slots * sizeof(*objects));
            if (grown) {
                objects = grown;
                memset(objects + previous_slots, 0,
                    (object_slots - previous_slots) * sizeof(*objects));
            }
            else ok = false;
            for (size_t i = 0; ok && i < adopted.len; i++) {
                n00bb_cache_module_object_t *object = &adopted.data[i];
                ok = n00bb_native_frames_add(native_frames, object->object,
                                             object->object_bytes);
                if (ok) objects[previous_slots + i] =
                    temporary_object_argument(object->object,
                                              object->object_bytes);
                ok = ok && objects[previous_slots + i];
            }
        }
    }
    if (ok && !lto && native->bitcode_count) {
        build_stage = "compiling C shims";
        ok = shim_object(native, analysis, debug_enabled, native_cpu,
                         &objects[modules + 3], diagnostics);
    }
    if (ok && !lto) {
        uint8_t *frame_object = nullptr;
        size_t frame_object_bytes = 0;
        ok = n00bb_native_frames_emit(native_frames, &analysis->target,
            &frame_object, &frame_object_bytes);
        n00bb_native_dependencies_note(dependencies,
            CORE_STRING_STATIC("<frames>"), 0, frame_object,
            frame_object_bytes, analysis->target.object_format, nullptr);
        if (ok) objects[modules + 1] = temporary_object_argument(
            frame_object, frame_object_bytes);
        core_free(frame_object);
        ok = ok && objects[modules + 1];
    }
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE native-support %.3f\n",
            n00bb_profile_seconds() - support_started);
    char *output = plan.output;
    char *staging = plan.staging;
    core_string_t output_name = core_string_borrow(output, plan.output_length);
    const char *runtime_archive = N00BB_RUNTIME_ARCHIVE;
    const char *runtime_bitcode = N00BB_RUNTIME_BITCODE;
    core_string_t archive_name = n00bb_archive_path(
        core_string_borrow(runtime_archive, strlen(runtime_archive)));
    char *archive = core_string_to_cstr(archive_name);
    core_free(archive_name.data);
    if (ok) build_stage = "linking native executable";
    core_target_desc_t link_target;
    bool cross = n00bb_cross_target(&link_target);
    char *cross_triple = cross
        ? n00bb_llvm_target_triple(link_target.triple) : nullptr;
    char *target_flag = nullptr;
    if (cross_triple) {
        core_buffer_t flag = {0};
        core_buffer_printf(&flag, "--target=%s", cross_triple);
        target_flag = core_string_to_cstr(core_buffer_string(&flag));
        core_buffer_release(&flag);
    }
    const char *linker = cross ? n00bb_toolchain()->clang
                               : n00bb_toolchain()->linker;
    if (ok && !linker) {
        n00bb_report(diagnostics, nullptr, N00B_DIAG_LINKER_NOT_FOUND,
            (core_diag_location_t){}, N00B_TEXT_NO_CLANG_WAS_FOUND_TO,
            N00BB_NO_ARGS);
        n00bb_report_help(diagnostics, N00B_TEXT_INSTALL_LLVM_OR_SET_N00B,
            N00BB_NO_ARGS);
        ok = false;
    }
    if (ok && !archive) {
        core_string_t runtime = n00bb_toolchain()->runtime;
        n00bb_report(diagnostics, nullptr, N00B_DIAG_RUNTIME_LIBRARY_MISSING,
            (core_diag_location_t){}, N00B_TEXT_THE_N00B_RUNTIME_LIBRARY_IS,
            N00BB_ARGS(ARG_NATIVE(runtime_archive), ARG_TEXT(runtime)));
        n00bb_report_help(diagnostics,
            N00B_TEXT_REINSTALL_THE_TOOLCHAIN_OR_REBUILD,
            N00BB_NO_ARGS);
        ok = false;
    }
    if (ok && archive) {
        program_link_t program = {
            .analysis = analysis, .args = args, .native = native,
            .objects = objects, .object_slots = object_slots,
            .linker = linker, .target_flag = target_flag, .archive = archive,
            .lto_modules = lto_modules, .lto_module_count = modules,
            .debug_enabled = debug_enabled, .native_cpu = native_cpu,
            .precise_stacks = !parse_cmdr_flag_present(args,
                CORE_STRING_STATIC("--gc-conservative-stacks")),
        };
        if (ok && lto) {
            build_stage = "link-time optimization";
            core_string_t runtime_path = n00bb_archive_path(
                core_string_borrow(runtime_bitcode, strlen(runtime_bitcode)));
            ok = runtime_path.data && n00bb_read_bitcode(runtime_path,
                    &lto_modules[modules])
                && lto_link(&program, true, objects, diagnostics);
            core_free(runtime_path.data);
            build_stage = "linking native executable";
        }
        n00bb_native_dependencies_finish(dependencies);
        double link_started = n00bb_profile_seconds();
        ok = ok && link_program(&program, nullptr, staging, output,
                                diagnostics);
        if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
            fprintf(stderr, "PROFILE native-link %.3f\n",
                n00bb_profile_seconds() - link_started);
        double output_started = n00bb_profile_seconds();
        if (ok) ok = finish_output(&plan, diagnostics);
#ifdef __APPLE__
        if (ok && debug_enabled && !plan.device
            && analysis->target.object_format == CORE_TARGET_OBJECT_MACH_O) {
            char *native_bundle = debug_bundle_path(output_name);
            char *dsymutil[] = {"/usr/bin/dsymutil", (char *)output, "-o",
                                native_bundle, nullptr};
            core_process_spec_t spec = {.arguments = dsymutil};
            core_process_t child;
            if (native_bundle && !core_process_start(&spec, &child))
                (void)core_process_wait(child, nullptr);
            core_free(native_bundle);
        }
#endif
        if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
            fprintf(stderr, "PROFILE native-output %.3f\n",
                n00bb_profile_seconds() - output_started);
    } else ok = false;
    double cache_started = n00bb_profile_seconds();
    if (ok) {
        bool stored = n00bb_cache_store(analysis->cache, link, analysis,
            native_plan_reused ? nullptr : kept.data,
            native_plan_reused ? 0 : kept.len);
        if (!lto && native_plan_identity && !native_plan_reused && stored) {
            const uint8_t *root_manifest = nullptr;
            size_t root_manifest_bytes = 0;
            for (size_t i = 0; i < kept.len; i++)
                if (core_string_eq(kept.data[i].module,
                        core_link_unit_root(link, 0)->module.identifier)) {
                    root_manifest = kept.data[i].dependencies;
                    root_manifest_bytes = kept.data[i].dependencies_bytes;
                    break;
                }
            n00bb_cache_native_plan_store(analysis->cache,
                native_plan_identity, adopted.data, adopted.len,
                root_manifest, root_manifest_bytes);
        }
    }
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE native-cache %.3f\n",
            n00bb_profile_seconds() - cache_started);
    double cleanup_started = n00bb_profile_seconds();
    for (size_t i = 0; i < kept.len; i++) {
        free((void *)kept.data[i].object);
        free((void *)kept.data[i].mutators);
        free((void *)kept.data[i].dependencies);
    }
    core_list_free(kept);
    core_list_free(adopted);
    core_list_free(native_plan_keys);
    core_dict_free(&mutator_decisions.decisions);
    core_dict_free(&mutator_decisions.definitions);
    core_list_free(mutator_decisions.allocators);
    release_output(&plan);
    core_free(archive);
    core_free(target_flag);
    core_free(cross_triple);
    for (size_t i = 0; i < object_slots; i++) {
        if (objects && objects[i]) {
            unlink(objects[i]);
            core_free(objects[i]);
        }
    }
    for (size_t i = 0; i < count + 1; i++)
        if (names) core_free(names[i].data);
    free(objects);
    if (lto_modules) {
        for (size_t i = 0; i < modules + 1; i++)
            core_buffer_release(&lto_modules[i]);
        free(lto_modules);
    }
    free(names);
    free(type_indices);
    for (size_t i = 0; i < global_binding_count; i++)
        core_free(global_bindings[i].native_name.data);
    free(global_bindings);
    free(finalizers);
    free(boxed_addresses);
    free(boxed_mutable_addresses);
    free(function_indices);
    n00bb_native_frames_free(native_frames);
    ir_storage_origin_free(storage_origin);
    n00bb_llvm_callback_bindings_free(callback_bindings);
    core_list_free(native_functions);
    core_list_free(order);
    if (!ok && !core_diagnostics_failed(diagnostics))
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            build_stage, "could not build the native executable `%.*s`",
            (int)output_name.u8_bytes, output_name.data);
    core_free(output);
    if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
        fprintf(stderr, "PROFILE native-cleanup %.3f\n",
            n00bb_profile_seconds() - cleanup_started);
    n00bb_native_dependencies_free(dependencies);
    return ok;
}

static core_link_declaration_t *
abi_declaration_for_symbol(void *context, parse_sym_entry_t *symbol)
{
    return link_declaration_for_symbol(context, symbol);
}

typedef struct {
    core_indexed_table_t *scopes;
    th_ctx *types;
    core_dict_t type_owners;
    core_dict_t generic_type_owners;
} n00bb_abi_source_context_t;

static parse_sym_entry_t *
abi_type_owner(void *context, th_type *type)
{
    n00bb_abi_source_context_t *sources = context;
    if (!sources || !sources->types || !type) return nullptr;
    uint64_t typehash = th_hash(sources->types, th_resolve(type));
    parse_sym_entry_t *owner = core_dict_get(&sources->type_owners,
        (uintptr_t)typehash, nullptr);
    if (owner) return canonical_symbol(owner);
    core_string_t name = {};
    size_t arguments = 0;
    if (!th_named_info(th_resolve(type), &name, nullptr, &arguments)
        || !arguments) return nullptr;
    th_type *base = th_name(sources->types, name);
    if (!base) return nullptr;
    typehash = th_hash(sources->types, base);
    owner = core_dict_get(&sources->generic_type_owners,
        (uintptr_t)typehash, nullptr);
    return owner ? canonical_symbol(owner) : nullptr;
}

static bool
abi_collect_type_owners(core_link_unit_t *link,
                        n00bb_abi_source_context_t *sources)
{
    if (!link || !sources || !sources->types) return false;
    core_dict_init(&sources->type_owners, nullptr, nullptr);
    core_dict_init(&sources->generic_type_owners, nullptr, nullptr);
    for (size_t i = 0; i < core_link_unit_translation_unit_count(link); i++) {
        core_translation_unit_t *unit = core_link_unit_translation_unit(link, i);
        n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
        if (!state || !state->annotations || !state->annotations->symtab
            || !state->ir_module
            || ir_module_types(state->ir_module) != sources->types)
            return false;
        for (parse_scope_t *scope = state->annotations->symtab->all_scopes;
             scope; scope = scope->all_next) {
            for (parse_sym_entry_t *symbol = scope->first_in_scope; symbol;
                 symbol = symbol->next_in_scope) {
                if (symbol->kind != PARSE_SYM_TYPEDEF || !symbol->type
                    || core_string_eq(symbol->adt_kind,
                        CORE_STRING_STATIC("alias"))) continue;
                bool shaped = symbol->member_scope
                    && (core_string_eq(symbol->member_scope->scope_tag,
                                       CORE_STRING_STATIC("flagset"))
                        || core_string_eq(symbol->member_scope->scope_tag,
                                          CORE_STRING_STATIC("variant"))
                        || core_string_eq(symbol->member_scope->scope_tag,
                                          CORE_STRING_STATIC("trait")));
                if (!symbol->adt_kind.u8_bytes && !shaped) continue;
                uintptr_t typehash = (uintptr_t)th_hash(sources->types,
                    th_resolve(symbol->type));
                core_dict_add(&sources->type_owners, typehash, symbol);
                th_type *reference = core_string_eq(symbol->adt_kind,
                        CORE_STRING_STATIC("object"))
                    ? th_type_definition(sources->types, symbol->type)
                    : nullptr;
                reference = reference ? th_resolve(reference) : nullptr;
                if (reference && th_kind_of(reference) == TH_INDIRECTION)
                    core_dict_add(&sources->type_owners,
                        (uintptr_t)th_hash(sources->types,
                            th_resolve(th_ind_referent(reference))),
                        symbol);
                if (core_string_eq(symbol->adt_kind,
                        CORE_STRING_STATIC("callback"))
                    || core_string_eq(symbol->adt_kind,
                        CORE_STRING_STATIC("object")))
                    core_dict_add(&sources->generic_type_owners,
                        typehash, symbol);
            }
        }
    }
    return true;
}

static core_hash_value_t
abi_scope_hash(void *value)
{
    return (core_hash_value_t)(uintptr_t)value;
}

static bool
abi_scope_equal(const void *left, const void *right)
{
    return left == right;
}

static bool
abi_source_of_node(void *context, parse_tree_t *node,
                   const core_translation_unit_t **unit,
                   parse_token_stream_t **tokens)
{
    n00bb_abi_source_context_t *sources = context;
    if (!sources || !sources->scopes || !node || !unit || !tokens)
        return false;
    parse_scope_t *scope = parse_node_is_token(node)
        ? node->num_parents ? parse_tree_scope(node->parents[0]) : nullptr
        : parse_tree_scope(node);
    for (; scope; scope = scope->parent) {
        const core_indexed_entry_t *entry = core_indexed_table_find(
            sources->scopes, scope);
        if (!entry) continue;
        n00bb_tu_state_t *state = entry->value;
        if (!state || !state->unit || !state->lex || !state->lex->tokens)
            return false;
        *unit = state->unit;
        *tokens = state->lex->tokens;
        return true;
    }
    return false;
}

static void
free_abi_artifact(void *payload)
{
    n00bb_abi_artifact_t *artifact = payload;
    if (!artifact) return;
    n00bb_abi_packed_tables_release(&artifact->packed);
    n00bb_abi_index_table_release(&artifact->index_table);
    core_free(artifact->object);
    core_free(artifact);
}

typedef struct {
    core_translation_unit_t *unit;
    ir_module_t *source;
    th_type *layer;
    th_type *shape;
} n00bb_wrapper_abi_instance_t;
core_list_decl(n00bb_wrapper_abi_instance_t);

static bool
collect_wrapper_abi_instances(core_link_unit_t *link,
    core_list_t(n00bb_wrapper_abi_instance_t) *instances)
{
    size_t count = core_link_unit_translation_unit_count(link);
    for (size_t i = 0; i < count; i++) {
        core_translation_unit_t *unit = core_link_unit_translation_unit(link,
            i);
        n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
        if (!state || !state->ir_module || !state->wrap_layer_types.buckets)
            continue;
        core_dict_foreach(&state->wrap_layer_types, entry) {
            th_type *layer = entry->value;
            if (!n00bb_abi_wrapper_instance_type(layer)) continue;
            th_type *shape = ir_type_definition(state->ir_module, layer);
            shape = shape ? th_resolve(shape) : nullptr;
            if (shape && th_kind_of(shape) == TH_INDIRECTION)
                shape = th_resolve(th_ind_referent(shape));
            if (!shape || !n00bb_abi_wrapper_instance_type(shape)) return false;
            n00bb_wrapper_abi_instance_t candidate = {
                .unit = unit, .source = state->ir_module,
                .layer = layer, .shape = shape,
            };
            size_t found = instances->len;
            for (size_t j = 0; j < instances->len; j++) {
                n00bb_wrapper_abi_instance_t *item = &instances->data[j];
                if (ir_type_eq(state->ir_module, item->layer, layer)) {
                    found = j;
                    break;
                }
            }
            if (found == instances->len)
                core_list_push(*instances, candidate);
            else if (!ir_layout_final(instances->data[found].source,
                    instances->data[found].shape,
                    ir_module_target(instances->data[found].source)))
                instances->data[found] = candidate;
        }
    }
    return true;
}

static bool
copy_wrapper_layouts(ir_module_t *source, ir_module_t *target, th_type *type,
                     core_dict_t *seen, uint32_t depth)
{
    type = type ? th_resolve(type) : nullptr;
    if (!type || depth > 128 || core_dict_contains(seen, type)) return true;
    if (!core_dict_add(seen, type, 1) || !ir_type_intern(target, type))
        return false;
    core_string_t name = ir_module_target(target);
    const ir_final_layout_t *layout = ir_layout_final(source, type, name);
    if (layout && !ir_layout_final(target, type, name)
        && !ir_layout_publish_final(target, type, name, layout)) return false;
    switch (th_kind_of(type)) {
    case TH_NAMED:
        for (size_t i = 0; i < th_named_nargs(type); i++) {
            const th_arg *arg = th_named_arg(type, i);
            if (arg && arg->kind == TH_ARG_TYPE
                && !copy_wrapper_layouts(source, target, arg->type, seen,
                    depth + 1)) return false;
        }
        return copy_wrapper_layouts(source, target,
            ir_type_definition(source, type), seen, depth + 1);
    case TH_INDIRECTION:
        return copy_wrapper_layouts(source, target, th_ind_referent(type),
            seen, depth + 1);
    case TH_SEQUENCE:
        return copy_wrapper_layouts(source, target, th_seq_elem(type), seen,
            depth + 1);
    case TH_RECORD:
        for (size_t i = 0; i < th_record_len(type); i++) {
            const th_member *member = th_record_member(type, i);
            if (!member || !copy_wrapper_layouts(source, target, member->type,
                    seen, depth + 1)) return false;
        }
        return true;
    default:
        return true;
    }
}

static bool
finish_emitted_abi(core_link_unit_t *link, core_string_t name,
    core_translation_unit_t *unit, core_source_file_t *source,
    parse_symtab_t *symbols, n00bb_abi_artifact_t *artifact, bool valid)
{
    if (!valid && unit->diagnostics)
        core_diagnostics_merge(core_link_unit_diagnostics(link),
                               unit->diagnostics);
    if (valid) {
        valid = core_link_unit_add_artifact(link, name,
            CORE_STRING_STATIC("n00bb.abi.object"), 1, 0, artifact,
            CORE_LINK_PAYLOAD_OWNED, free_abi_artifact);
        if (valid) artifact = nullptr;
    }
    free_abi_artifact(artifact);
    core_translation_unit_release(unit);
    core_source_file_release(source);
    if (symbols) parse_symtab_free(symbols);
    return valid;
}

static bool
emit_synthetic_abi(core_link_unit_t *link, n00bb_link_analysis_t *analysis,
    core_translation_unit_t *source_unit, ir_module_t *module,
    core_string_t name, bool debug_enabled,
    n00bb_abi_source_context_t *sources, bool valid)
{
    core_source_file_t source = {0};
    core_translation_unit_t unit = {0};
    parse_symtab_t *symbols = parse_symtab_new();
    if (symbols) {
        parse_symtab_push_scope_all(symbols, CORE_STRING_STATIC("module"));
        parse_scope_t *scope = parse_symtab_current_scope(symbols,
                                                          core_string_empty());
        if (scope) scope->scope_tag = CORE_STRING_STATIC("module");
    }
    n00bb_abi_artifact_t *artifact = core_alloc(n00bb_abi_artifact_t);
    n00bb_tu_state_t *source_state = tu_state(source_unit);
    valid = valid && module && source_state && source_state->lex
        && source_state->lex->tokens && symbols && artifact
        && core_source_file_init(&source,
            core_source_file_path(&source_unit->source),
            core_source_file_contents(&source_unit->source));
    if (valid)
        core_source_file_set_identity(&source,
            core_source_file_identity(&source_unit->source));
    valid = valid
        && core_translation_unit_init(&unit,
            &(core_module_spec_t){.identifier = name}, &source)
        && core_translation_unit_finalize_imports(&unit)
        && n00bb_abi_emit_unit(nullptr, &unit, n00bb_package_id(source_unit),
            symbols, source_state->lex->tokens, module, &analysis->target,
            debug_enabled ? N00B_ABI_CAP_DEBUG : 0,
            abi_declaration_for_symbol, analysis, nullptr, nullptr,
            abi_type_owner, sources, nullptr,
            &artifact->packed, &artifact->index_table,
            &artifact->object, &artifact->object_bytes);
    return finish_emitted_abi(link, name, &unit, &source, symbols, artifact,
                              valid);
}

static bool
emit_wrapper_abi(core_link_unit_t *link, n00bb_link_analysis_t *analysis,
    const n00bb_wrapper_abi_instance_t *instance, bool debug_enabled,
    n00bb_abi_source_context_t *sources)
{
    core_buffer_t *module_name = core_buffer_empty();
    core_buffer_printf(module_name, "$wrap$%016llx",
        (unsigned long long)th_hash(ir_module_types(instance->source),
            instance->layer));
    core_string_t name = core_buffer_take_string(module_name);
    ir_module_t *module = name.data ? ir_module_new(
        ir_module_ctx(instance->source), name,
        ir_module_profile(instance->source),
        ir_module_target(instance->source)) : nullptr;
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    bool valid = module
        && ir_layout_final(instance->source, instance->shape,
            ir_module_target(instance->source))
        && copy_wrapper_layouts(instance->source, module, instance->layer,
            &seen, 0);
    core_dict_free(&seen);
    valid = emit_synthetic_abi(link, analysis, instance->unit, module, name,
        debug_enabled, sources, valid);
    if (valid) core_list_push(analysis->wrapper_abi_modules, module);
    return valid;
}

static bool
emit_specialization_abi(core_link_unit_t *link,
                        n00bb_link_analysis_t *analysis,
                        const n00bb_specialization_t *specialization,
                        bool debug_enabled,
                        n00bb_abi_source_context_t *sources)
{
    ir_module_t *module = specialization->instance->owner;
    ir_module_t *owner = specialization->generic->owner;
    core_translation_unit_t *generic = unit_for_ir_module(analysis, owner);
    if (!generic) generic = n00bb_unit_named(analysis, ir_module_name(owner));
    core_string_t name = core_string_dup(ir_module_name(module));
    return emit_synthetic_abi(link, analysis, generic, module, name,
        debug_enabled, sources, true);
}

static bool
abi_sources_open(core_link_unit_t *link, n00bb_abi_source_context_t *sources)
{
    sources->scopes = core_indexed_table_new(1, UINT32_MAX, abi_scope_hash,
                                             abi_scope_equal);
    bool valid = sources->scopes != nullptr;
    size_t count = core_link_unit_translation_unit_count(link);
    for (size_t i = 0; valid && i < count; i++) {
        core_translation_unit_t *unit = core_link_unit_translation_unit(link,
            i);
        n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
        if (!state || !state->annotations || !state->annotations->symtab
            || !state->lex || !state->lex->tokens || !state->ir_module)
            return false;
        th_ctx *types = ir_module_types(state->ir_module);
        if (!types || (sources->types && sources->types != types))
            return false;
        sources->types = types;
        for (parse_scope_t *scope = state->annotations->symtab->all_scopes;
             valid && scope; scope = scope->all_next) {
            const core_indexed_entry_t *entry = core_indexed_table_intern(
                sources->scopes, scope, state, nullptr);
            valid = entry && entry->value == state;
        }
    }
    return valid && abi_collect_type_owners(link, sources);
}

static void
abi_sources_close(n00bb_abi_source_context_t *sources)
{
    if (sources->scopes) core_indexed_table_free(sources->scopes);
    core_dict_free(&sources->type_owners);
    core_dict_free(&sources->generic_type_owners);
}

static bool
abi_emit_source_unit(core_link_unit_t *link, n00bb_link_analysis_t *analysis,
                     core_translation_unit_t *unit, bool debug_enabled,
                     n00bb_abi_source_context_t *sources,
                     n00bb_abi_artifact_t *artifact)
{
    n00bb_tu_state_t *state = tu_state(unit);
    const n00bb_abi_graph_source_t *graphs = n00bb_embed_graph_source(unit,
        analysis, n00bb_static_eval_graph(unit, analysis));
    for (size_t i = 0; state && i < state->embed_inputs.len; i++)
        if (state->embed_inputs.data[i].diagnosed) return false;
    return n00bb_abi_emit_unit(link, unit, n00bb_package_id(unit),
        state->annotations->symtab, state->lex->tokens, state->ir_module,
        &analysis->target, debug_enabled ? N00B_ABI_CAP_DEBUG : 0,
        abi_declaration_for_symbol, analysis,
        abi_source_of_node, sources, abi_type_owner, sources, graphs,
        &artifact->packed, &artifact->index_table,
        &artifact->object, &artifact->object_bytes);
}

bool
n00bb_emit_abi_artifacts(core_link_unit_t *link,
                         n00bb_link_analysis_t *analysis,
                         bool debug_enabled)
{
    if (!link || !analysis || !core_link_unit_graph_is_finalized(link)
        || core_link_unit_stage_state(link,
            N00BB_LINK_STAGE_IR_BINDINGS) != CORE_LINK_STAGE_COMPLETE)
        return false;
    n00bb_abi_source_context_t sources = {0};
    core_list_t(n00bb_wrapper_abi_instance_t) wrapper_instances = {0};
    bool valid = abi_sources_open(link, &sources)
        && collect_wrapper_abi_instances(link, &wrapper_instances);
    size_t count = core_link_unit_translation_unit_count(link);
    for (size_t i = 0; valid && i < count; i++) {
        core_translation_unit_t *unit = core_link_unit_translation_unit(link,
            i);
        n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
        if (!state || !state->ir_module) {
            valid = false;
            break;
        }
        n00bb_abi_artifact_t *artifact = core_alloc(n00bb_abi_artifact_t);
        n00bb_cache_module_object_t cached = {0};
        bool from_cache = state->interface_module
            && n00bb_cache_module_object(analysis->cache,
                ir_module_name(state->ir_module), &cached);
        if (!from_cache && state->interface_module) {
            cached.abi = library_abi_object(analysis,
                unit->module.identifier, &cached.abi_bytes);
            from_cache = cached.abi && cached.abi_bytes;
        }
        if (from_cache) {
            artifact->object = core_alloc_array(uint8_t, cached.abi_bytes);
            if (artifact->object)
                memcpy(artifact->object, cached.abi, cached.abi_bytes);
            artifact->object_bytes = cached.abi_bytes;
        }
        bool emitted = from_cache ? artifact->object != nullptr
            : abi_emit_source_unit(link, analysis, unit, debug_enabled,
                                   &sources, artifact);
        if (!emitted) {
            free_abi_artifact(artifact);
            valid = false;
            break;
        }
        if (!core_link_unit_add_artifact(link, unit->module.identifier,
                CORE_STRING_STATIC("n00bb.abi.object"), 1, 0, artifact,
                CORE_LINK_PAYLOAD_OWNED, free_abi_artifact)) {
            free_abi_artifact(artifact);
            valid = false;
            break;
        }
    }
    for (size_t i = 0; valid
         && i < analysis->specializations.len; i++) {
        valid = emit_specialization_abi(link, analysis,
            &analysis->specializations.data[i], debug_enabled, &sources);
    }
    for (size_t i = 0; valid && i < wrapper_instances.len; i++)
        valid = emit_wrapper_abi(link, analysis, &wrapper_instances.data[i],
            debug_enabled, &sources);
    core_list_free(wrapper_instances);
    abi_sources_close(&sources);
    return valid;
}

bool
n00bb_register_library_abi(core_link_unit_t *link,
                           n00bb_link_analysis_t *analysis)
{
    th_env *environment = analysis ? analysis->interface_environment
                                   : nullptr;
    size_t count = link ? core_link_unit_translation_unit_count(link) : 0;
    bool ok = environment != nullptr;
    for (size_t i = 0; ok && i < count; i++) {
        core_translation_unit_t *unit = core_link_unit_translation_unit(link,
            i);
        if (!library_unit(unit)) continue;
        core_link_artifact_view_t view = {0};
        const n00bb_abi_artifact_t *artifact =
            core_link_unit_require_artifact(link, unit->module.identifier,
                CORE_STRING_STATIC("n00bb.abi.object"), 1, &view)
            ? view.payload : nullptr;
        ok = artifact && artifact->object && artifact->object_bytes
            && th_env_register_metadata(environment,
                   TH_ENV_METADATA_ENVIRONMENT, unit->module.identifier,
                   CORE_STRING_STATIC(N00BB_LIBRARY_ABI_KEY), 1,
                   artifact->object, artifact->object_bytes);
    }
    return ok;
}

static bool
n00bb_write_abi_bytes(core_string_t requested, const uint8_t *object,
                      size_t object_bytes, core_translation_unit_t *unit,
                      core_diagnostics_t *diagnostics)
{
    if (!requested.data || !requested.u8_bytes || !object || !object_bytes)
        return false;
    char *path = core_string_to_cstr(requested);
    errno = 0;
    bool saved = core_os_write_file_atomic(requested, object, object_bytes);
    int failure = saved ? 0 : errno;
    (void)unit;
    if (!saved)
        report_output_failure(diagnostics, path, failure ? failure : EIO);
    core_free(path);
    return saved;
}

bool
n00bb_write_module_abi_artifacts(core_link_unit_t *link,
                                 core_string_t directory,
                                 core_diagnostics_t *diagnostics)
{
    bool saved = link && directory.data;
    size_t count = saved ? core_link_unit_translation_unit_count(link) : 0;
    for (size_t i = 0; saved && i < count; i++) {
        core_translation_unit_t *unit = core_link_unit_translation_unit(link,
                                                                        i);
        core_link_artifact_view_t view = {0};
        if (!unit || !core_link_unit_require_artifact(link,
                unit->module.identifier,
                CORE_STRING_STATIC("n00bb.abi.object"), 1, &view))
            continue;
        const n00bb_abi_artifact_t *artifact = view.payload;
        if (!artifact || !artifact->object || !artifact->object_bytes)
            continue;
        core_buffer_t path = {0};
        core_buffer_printf(&path, "%.*s/%.*s.n00bm",
            (int)directory.u8_bytes, directory.data,
            (int)unit->module.identifier.u8_bytes,
            unit->module.identifier.data);
        saved = n00bb_write_abi_bytes(core_buffer_string(&path),
            artifact->object, artifact->object_bytes, unit, diagnostics);
        core_buffer_release(&path);
    }
    return saved;
}

static bool
n00bb_validate_linked_metadata(const uint8_t *metadata, size_t bytes,
                               void *context)
{
    n00b_abi_image_descriptor_v1 image = {
        .descriptor_version = 1,
        .metadata = (const n00b_abi_header_v1 *)metadata,
        .metadata_bytes = bytes,
    };
    return n00b_abi_v1_validate_image(&image, context) == N00B_ABI_OK;
}

static bool
n00bb_link_abi_artifact(core_link_unit_t *link,
                        n00bb_link_analysis_t *analysis,
                        const core_target_desc_t *target,
                        bool final_image,
                        uint8_t **out_object, size_t *out_object_bytes,
                        core_diagnostics_t *diagnostics)
{
    size_t unit_count = core_link_unit_translation_unit_count(link);
    size_t specialization_end = unit_count + analysis->specializations.len;
    size_t count = specialization_end + analysis->wrapper_abi_modules.len;
    n00bb_abi_object_input_t *inputs = core_alloc_array(
        n00bb_abi_object_input_t, count);
    bool valid = unit_count != 0;
    for (size_t i = 0; valid && i < count; i++) {
        core_translation_unit_t *unit = i < unit_count
            ? core_link_unit_translation_unit(link, i) : nullptr;
        core_string_t module = unit ? unit->module.identifier
            : i < specialization_end
                ? ir_module_name(analysis->specializations
                    .data[i - unit_count].instance->owner)
                : ir_module_name(analysis->wrapper_abi_modules
                    .data[i - specialization_end]);
        core_link_artifact_view_t view = {0};
        if ((i < unit_count && !unit)
            || !core_link_unit_require_artifact(link, module,
                CORE_STRING_STATIC("n00bb.abi.object"), 1, &view)
            || !view.payload) {
            valid = false;
            break;
        }
        const n00bb_abi_artifact_t *artifact = view.payload;
        if (!artifact->object || !artifact->object_bytes) {
            valid = false;
            break;
        }
        inputs[i] = (n00bb_abi_object_input_t){
            .module = module,
            .object = artifact->object,
            .object_bytes = artifact->object_bytes,
        };
    }
    uint8_t *object = nullptr;
    size_t object_bytes = 0;
    const ir_module_t **modules = core_alloc_array(const ir_module_t *,
                                                    count);
    if (valid && !modules) valid = false;
    for (size_t i = 0; valid && i < count; i++) {
        if (i >= specialization_end) {
            modules[i] = analysis->wrapper_abi_modules.data[
                i - specialization_end];
            continue;
        }
        if (i >= unit_count) {
            modules[i] = analysis->specializations.data[i - unit_count]
                .instance->owner;
            continue;
        }
        core_translation_unit_t *unit = core_link_unit_translation_unit(link,
            i);
        n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
        if (!state || !state->ir_module) {
            valid = false;
            break;
        }
        ir_module_t *body = interface_body_module(analysis,
                                                  unit->module.identifier);
        modules[i] = body ? body : state->ir_module;
    }
    if (!analysis->link_types) analysis->link_types = th_ctx_new();
    n00bb_abi_semantics_t semantics = {
        .environment = analysis->environment,
        .modules = modules,
        .module_count = count,
        .types = analysis->link_types,
        .cache = analysis->cache,
    };
    core_string_t failure_stage = {};
    n00bb_abi_index_plan_failure_t plan_failure = {0};
    n00bb_abi_native_rebase_failure_t rebase_failure = {0};
    n00b_abi_error_v1 validation_error = {0};
    if (valid) valid = n00bb_abi_link_objects_with_semantics(link, target,
        inputs, count, !final_image || analysis->keep_summaries,
        n00bb_abi_link_semantic_rows, &semantics,
        final_image ? n00bb_validate_linked_metadata : nullptr,
        &validation_error,
        &object, &object_bytes, &failure_stage, &plan_failure,
        &rebase_failure);
    core_free(modules);
    core_free(inputs);
    if (!valid) {
        core_buffer_t message = {0};
        core_buffer_printf(&message, "could not link library ABI objects%s%.*s",
            failure_stage.data ? " at " : "",
            (int)failure_stage.u8_bytes, failure_stage.data);
        if (plan_failure.reason.data)
            core_buffer_printf(&message,
                ": input %zu table %u row %u (%.*s)",
                plan_failure.input, plan_failure.table_kind,
                plan_failure.row_index, (int)plan_failure.reason.u8_bytes,
                plan_failure.reason.data);
        if (plan_failure.reason.data
            && plan_failure.table_kind == N00B_ABI_TABLE_LAYOUT)
            core_buffer_printf(&message,
                "; owner type %u points to layout %u",
                plan_failure.owner_type_index,
                plan_failure.owner_row_index);
        if (plan_failure.reason.data
            && plan_failure.table_kind == N00B_ABI_TABLE_TYPE)
            core_buffer_printf(&message,
                "; type kind %u flags %u hash %llu",
                plan_failure.type_kind, plan_failure.type_flags,
                (unsigned long long)plan_failure.typehash);
        if (plan_failure.reason.data && plan_failure.input < count) {
            core_translation_unit_t *requester =
                core_link_unit_translation_unit(link, plan_failure.input);
            if (requester && requester->module.identifier.data)
                core_buffer_printf(&message, "; requesting module %.*s",
                    (int)requester->module.identifier.u8_bytes,
                    requester->module.identifier.data);
        }
        if (plan_failure.name.bytes) {
            core_buffer_append_string(&message, plan_failure.table_kind
                    == N00B_ABI_TABLE_REQUIREMENT
                ? CORE_STRING_STATIC("; required symbol ")
                : CORE_STRING_STATIC("; current type "));
            core_buffer_append(&message,
                (const char *)plan_failure.name.bytes,
                plan_failure.name.length);
        }
        if (plan_failure.prior_row_index) {
            core_buffer_printf(&message, "; prior input %zu row %u",
                plan_failure.prior_input, plan_failure.prior_row_index);
            if (plan_failure.type_kind == N00B_ABI_TYPE_VARIABLE)
                core_buffer_printf(&message,
                    "; variable constraints %u%s vs %u%s",
                    plan_failure.constraint_count,
                    plan_failure.imported_type_variable ? " (import)" : "",
                    plan_failure.prior_constraint_count,
                    plan_failure.prior_imported_type_variable
                        ? " (import)" : "");
            if (plan_failure.prior_name.bytes) {
                core_buffer_append(&message, "; prior type ", 13);
                core_buffer_append(&message,
                    (const char *)plan_failure.prior_name.bytes,
                    plan_failure.prior_name.length);
            }
        }
        if (rebase_failure.reason.data)
            core_buffer_printf(&message,
                ": table %u row %u input %zu section %u (%.*s)",
                rebase_failure.table_kind, rebase_failure.row_index,
                rebase_failure.input, rebase_failure.local_section,
                (int)rebase_failure.reason.u8_bytes,
                rebase_failure.reason.data);
        if (validation_error.status)
            core_buffer_printf(&message,
                ": status %u table %u row %u offset %llu",
                validation_error.status, validation_error.table_kind,
                validation_error.record_index,
                (unsigned long long)validation_error.byte_offset);
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "linking the program's ABI metadata", "%.*s",
            (int)message.byte_len, message.data);
        core_buffer_release(&message);
        return false;
    }
    *out_object = object;
    *out_object_bytes = object_bytes;
    return true;
}

bool
n00bb_write_library_abi_artifact(core_link_unit_t *link,
                                 n00bb_link_analysis_t *analysis,
                                 const core_target_desc_t *target,
                                 parse_cmdr_result_t *args,
                                 core_diagnostics_t *diagnostics)
{
    core_string_t requested = parse_cmdr_flag_str(args,
        CORE_STRING_STATIC("--output"));
    if (!requested.data || !requested.u8_bytes) {
        n00bb_report(diagnostics, nullptr, N00B_DIAG_LIBRARY_NEEDS_OUTPUT,
            (core_diag_location_t){}, N00B_TEXT_LIBRARY_NEEDS_OUTPUT_FILE_FOR,
            N00BB_NO_ARGS);
        return false;
    }
    uint8_t *object = nullptr;
    size_t object_bytes = 0;
    if (!n00bb_link_abi_artifact(link, analysis, target, false, &object,
                                 &object_bytes, diagnostics)) return false;
    bool saved = n00bb_write_abi_bytes(requested, object, object_bytes,
        nullptr, diagnostics);
    core_free(object);
    return saved;
}
