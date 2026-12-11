#include "mir_link.h"

#ifdef N00BB_HAVE_JIT

#include "diagnostics.h"
#include "n00b-abi-v1.h"
#include "runtime_panic.h"

#include "lib/alloc.h"
#include "lib/dict.h"
#include "lib/list.h"

#include <mir-gen.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*hook_t)(void);
typedef void *retained_t;

core_list_decl(retained_t);

struct n00bb_mir_session {
    MIR_context_t ctx;
    n00bb_jit_t *jit;
    uint32_t generation;
    uint32_t published;
    MIR_module_t loaded;
    core_dict_t functions;
    core_dict_t globals;
    core_dict_t shims;
    core_list_t(retained_t) retained;
    n00b_abi_image_descriptor_v1 descriptor;
    const void **functions_table;
    uint32_t function_count;
    hook_t *initializers;
    size_t initializer_count;
    n00b_jit_tls_key_t *thread_keys;
    size_t thread_key_count;
    uint8_t *thread_template;
    n00b_jit_storage_generation_t *storage_generations;
    size_t storage_generation_count;
    void *gc_finalize;
    void *ref_address_boxed;
    void *ref_address_mut_boxed;
    const n00b_jit_section_bases_t *section_bases;
    void (*save_args)(int32_t argc, char **argv);
    uint32_t (*register_image)(const n00b_abi_image_descriptor_v1 *image,
                               uint64_t *generation, void *error);
    uint32_t (*extend_image)(const n00b_abi_image_descriptor_v1 *image,
                             uint64_t *generation, void *error);
    const void *(*current_snapshot)(void);
    int32_t (*bind_functions)(const void *const *addresses, uint32_t count);
    void (*set_start_hook)(hook_t hook);
    void (*set_exit_hook)(hook_t hook);
    void (*fail)(uint32_t kind, uint64_t value);
    hook_t relocate;
    hook_t detach;
    hook_t cache_tables;
};

typedef n00bb_mir_session_t jit_program_t;

static jit_program_t *active;
static const n00bb_mir_link_t *resolving;

static void
retain(jit_program_t *program, void *resource)
{
    core_list_push(program->retained, resource);
}

static void
forget_keys(core_dict_t *dict)
{
    core_dict_foreach(dict, entry) core_dict_string_key_free(entry->key);
    core_dict_free(dict);
}

static void
program_free(void *opaque)
{
    jit_program_t *program = opaque;
    if (active == program) active = nullptr;
    MIR_gen_finish(program->ctx);
    MIR_finish(program->ctx);
    for (size_t i = 0; i < program->retained.len; i++)
        core_free(program->retained.data[i]);
    core_list_free(program->retained);
    forget_keys(&program->functions);
    forget_keys(&program->globals);
    forget_keys(&program->shims);
    core_free(program->functions_table);
    core_free(program->initializers);
    core_free(program->thread_keys);
    core_free(program->thread_template);
    core_free(program->storage_generations);
    core_free(program);
}

static void
image_free(void *image)
{
    n00bb_jit_image_free(image);
}

n00bb_mir_session_t *
n00bb_mir_session(n00bb_jit_t *jit)
{
    return active && active->jit == jit ? active : nullptr;
}

MIR_context_t
n00bb_mir_session_context(const n00bb_mir_session_t *session)
{
    return session->ctx;
}

uint32_t
n00bb_mir_session_generation(const n00bb_mir_session_t *session)
{
    return session->generation;
}

static void *
known(const core_dict_t *dict, core_string_t symbol, bool *found)
{
    *found = false;
    return core_dict_get((core_dict_t *)dict, &symbol, found);
}

bool
n00bb_mir_session_defines(const n00bb_mir_session_t *session,
                          core_string_t symbol)
{
    bool found = false;
    known(&session->functions, symbol, &found);
    return found;
}

bool
n00bb_mir_session_stores(const n00bb_mir_session_t *session,
                         core_string_t symbol)
{
    bool found = false;
    known(&session->globals, symbol, &found);
    return found;
}

bool
n00bb_mir_session_thread_offset(const n00bb_mir_session_t *session,
                                uint64_t key, uint64_t *offset)
{
    for (size_t i = 0; i < session->thread_key_count; i++)
        if (session->thread_keys[i].key == key) {
            *offset = session->thread_keys[i].offset;
            return true;
        }
    return false;
}

void
n00bb_mir_session_discard(n00bb_mir_session_t *session)
{
    DLIST(MIR_module_t) *modules = MIR_get_module_list(session->ctx);
    session->loaded = DLIST_TAIL(MIR_module_t, *modules);
}

bool
n00bb_mir_session_new_shim(n00bb_mir_session_t *session, core_string_t source)
{
    bool found = false;
    known(&session->shims, source, &found);
    if (!found)
        core_dict_put(&session->shims, core_dict_string_key_copy(source),
                      session);
    return !found;
}

static void
remember(core_dict_t *dict, core_string_t symbol, void *address)
{
    bool found = false;
    known(dict, symbol, &found);
    if (!found && address)
        core_dict_put(dict, core_dict_string_key_copy(symbol), address);
}

static void
publish_bridge(jit_program_t *program, n00b_jit_bridge_t *bridge)
{
    bridge->gc_finalize = program->gc_finalize;
    bridge->ref_address_boxed = program->ref_address_boxed;
    bridge->ref_address_mut_boxed = program->ref_address_mut_boxed;
    bridge->section_bases = program->section_bases;
    bridge->storage_generations = program->storage_generations;
    bridge->storage_generation_count = program->storage_generation_count;
}

static bool
publish_image(jit_program_t *program, n00b_jit_bridge_t *bridge)
{
    if (!program->published)
        return !program->register_image(&program->descriptor, nullptr,
                                         nullptr);
    n00b_jit_storage_generation_t *generations = core_alloc_array(
        n00b_jit_storage_generation_t, program->storage_generation_count + 1);
    memcpy(generations, program->storage_generations,
           program->storage_generation_count * sizeof(*generations));
    generations[program->storage_generation_count] =
        (n00b_jit_storage_generation_t){
            .snapshot = program->current_snapshot(),
            .section_bases = bridge->section_bases,
        };
    if (program->extend_image(&program->descriptor, nullptr, nullptr)) {
        core_free(generations);
        return false;
    }
    if (program->storage_generations)
        retain(program, program->storage_generations);
    program->storage_generations = generations;
    program->storage_generation_count++;
    return true;
}

static int
program_entry(int argc, char **argv)
{
    jit_program_t *program = active;
    n00b_jit_bridge_t *bridge = n00bb_jit_bridge(program->jit);
    bool first = !program->published;
    if (first) program->save_args(argc, argv);
    if (!publish_image(program, bridge)
        || program->bind_functions(program->functions_table,
                                   program->function_count))
        program->fail(N00BB_FAILURE_INVARIANT,
                      N00BB_INVARIANT_METADATA_REJECTED);
    program->published++;
    publish_bridge(program, bridge);
    if (first) {
        program->set_start_hook(program->relocate);
        program->set_exit_hook(program->detach);
        program->relocate();
    }
    else program->cache_tables();
    for (size_t i = 0; i < program->initializer_count; i++)
        program->initializers[i]();
    return 0;
}

static void *
resolve(const char *name)
{
    core_string_t symbol = core_string_borrow(name, strlen(name));
    bool found = false;
    void *address = active ? known(&active->globals, symbol, &found)
                           : nullptr;
    if (!found) address = n00bb_jit_image_symbol(resolving->image, symbol);
    if (!address) address = n00bb_jit_lookup(resolving->jit, name);
    if (!address) address = dlsym(RTLD_DEFAULT, name);
    return address;
}

static void *
function_address(const n00bb_mir_link_t *link, ir_func_t *function)
{
    MIR_item_t item = n00bb_mir_lower_item(link->lower, function);
    if (item) return item->addr;
    jit_program_t *program = n00bb_mir_session(link->jit);
    if (!program || !function) return nullptr;
    bool found = false;
    return known(&program->functions,
                 n00bb_mir_function_symbol(link->lower, function), &found);
}

static const char *
glue_name(char *out, size_t bytes, const char *name, uint32_t generation)
{
    if (generation > 1) snprintf(out, bytes, "%s_%u", name, generation);
    else snprintf(out, bytes, "%s", name);
    return out;
}

static void *
glue_address(const n00bb_mir_link_t *link, const char *name,
             uint32_t generation)
{
    char module_name[64], function_name[96];
    glue_name(module_name, sizeof module_name, "n00b_glue", generation);
    glue_name(function_name, sizeof function_name, name, generation);
    DLIST(MIR_module_t) *modules = MIR_get_module_list(link->ctx);
    for (MIR_module_t module = DLIST_TAIL(MIR_module_t, *modules); module;
         module = DLIST_PREV(MIR_module_t, module)) {
        if (strcmp(module->name, module_name)) continue;
        for (MIR_item_t item = DLIST_HEAD(MIR_item_t, module->items); item;
             item = DLIST_NEXT(MIR_item_t, item))
            if (item->item_type == MIR_func_item
                && !strcmp(item->u.func->name, function_name))
                return item->addr;
    }
    return nullptr;
}

static void *
root_address(const n00bb_mir_link_t *link, const char *alias)
{
    return function_address(link, link->native_root(link->context, alias));
}

static uint32_t
next_generation(const n00bb_mir_link_t *link)
{
    jit_program_t *program = n00bb_mir_session(link->jit);
    return program ? program->generation + 1 : 1;
}

static bool
dispatcher(const n00bb_mir_link_t *link, const char *name, bool finalizer,
           const n00bb_llvm_finalizer_binding_t *bindings, size_t count,
           core_diagnostics_t *diagnostics)
{
    uint32_t *indices = core_alloc_array(uint32_t, count ? count : 1);
    ir_func_t **functions = core_alloc_array(ir_func_t *, count ? count : 1);
    for (size_t i = 0; i < count; i++) {
        indices[i] = bindings[i].type_index;
        functions[i] = bindings[i].function;
    }
    char named[96];
    core_string_t reason = {0};
    bool ok = n00bb_mir_lower_dispatcher(link->lower,
        glue_name(named, sizeof named, name, next_generation(link)),
        finalizer, indices, functions, count, &reason);
    core_free(indices);
    core_free(functions);
    if (!ok)
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "generating the MIR program glue", "%.*s",
            (int)reason.u8_bytes, reason.data);
    return ok;
}

bool
n00bb_mir_link_glue(const n00bb_mir_link_t *link,
                    core_diagnostics_t *diagnostics)
{
    const n00bb_linked_program_t *linked = link->linked;
    char module_name[64];
    MIR_new_module(link->ctx, glue_name(module_name, sizeof module_name,
                                        "n00b_glue", next_generation(link)));
    bool ok = dispatcher(link, "n00b_glue_gc_finalize", true,
                         linked->finalizers, linked->finalizer_count,
                         diagnostics)
        && dispatcher(link, "n00b_glue_ref_address_boxed", false,
                      linked->boxed_addresses, linked->boxed_address_count,
                      diagnostics)
        && dispatcher(link, "n00b_glue_ref_address_mut_boxed", false,
                      linked->boxed_mutable_addresses,
                      linked->boxed_mutable_address_count, diagnostics);
    MIR_finish_module(link->ctx);
    return ok;
}

static bool
runtime_entry_points(jit_program_t *program, n00bb_jit_t *jit)
{
    program->save_args = n00bb_jit_lookup(jit, "n00b_os_save_args");
    program->register_image = n00bb_jit_lookup(jit,
        "n00b_abi_v1_register_linked_image");
    program->extend_image = n00bb_jit_lookup(jit,
        "n00b_abi_v1_extend_linked_image");
    program->current_snapshot = n00bb_jit_lookup(jit,
        "n00b_abi_v1_current_snapshot");
    program->bind_functions = n00bb_jit_lookup(jit,
        "n00b_abi_v1_bind_runtime_function_addresses");
    program->set_start_hook = n00bb_jit_lookup(jit,
        "n00b_os_set_thread_start_hook");
    program->set_exit_hook = n00bb_jit_lookup(jit,
        "n00b_os_set_thread_exit_hook");
    program->fail = n00bb_jit_lookup(jit, "n00bb_runtime_fail");
    return program->save_args && program->register_image
        && program->extend_image && program->current_snapshot
        && program->bind_functions && program->set_start_hook
        && program->set_exit_hook && program->fail;
}

static bool
function_table(jit_program_t *program, const n00bb_mir_link_t *link)
{
    const n00bb_linked_program_t *linked = link->linked;
    uint32_t count = 1;
    for (size_t i = 0; i < linked->function_count; i++)
        if (linked->functions[i].index >= count)
            count = linked->functions[i].index + 1;
    if (program->functions_table) retain(program, program->functions_table);
    program->functions_table = core_alloc_array(const void *, count);
    program->function_count = count;
    for (size_t i = 0; i < linked->function_count; i++)
        program->functions_table[linked->functions[i].index] =
            function_address(link, linked->functions[i].function);
    return true;
}

static bool
initializers(jit_program_t *program, const n00bb_mir_link_t *link,
             bool first)
{
    core_free(program->initializers);
    program->initializers = core_alloc_array(hook_t,
        link->initializer_count ? link->initializer_count : 1);
    program->initializer_count = 0;
    for (size_t i = 0; i < link->initializer_count; i++) {
        ir_func_t *function = link->function_named(link->context,
                                                   link->initializers[i]);
        MIR_item_t item = n00bb_mir_lower_item(link->lower, function);
        if (!item && !first) continue;
        if (!item) return false;
        program->initializers[program->initializer_count++] =
            (hook_t)item->addr;
    }
    return true;
}

static bool
threads(jit_program_t *program, const n00bb_mir_link_t *link)
{
    uint64_t template_bytes = 0;
    const uint8_t *image_template = n00bb_jit_image_thread_template(
        link->image, &template_bytes);
    uint64_t size = link->thread_size > template_bytes ? link->thread_size
                                                       : template_bytes;
    program->thread_template = core_alloc_array(uint8_t, size ? size : 1);
    memcpy(program->thread_template, image_template, template_bytes);
    program->thread_keys = core_alloc_array(n00b_jit_tls_key_t,
        link->thread_key_count ? link->thread_key_count : 1);
    memcpy(program->thread_keys, link->thread_keys,
           link->thread_key_count * sizeof(*program->thread_keys));
    program->thread_key_count = link->thread_key_count;
    n00b_jit_bridge_t *bridge = n00bb_jit_bridge(link->jit);
    if (!bridge) return false;
    bridge->gc_allocate = root_address(link, "n00b_gc_allocate");
    bridge->gc_enter_blocking_from = root_address(link,
        "n00b_gc_enter_blocking_from");
    bridge->tls_size = size;
    bridge->tls_template = program->thread_template;
    bridge->tls_keys = program->thread_keys;
    bridge->tls_key_count = program->thread_key_count;
    program->relocate = (hook_t)root_address(link, "n00b_abi_tls_relocate");
    program->detach = (hook_t)root_address(link, "n00b_gc_detach_thread");
    program->cache_tables = (hook_t)function_address(link,
        link->function_named(link->context,
                             CORE_STRING_STATIC("sys.internal.abi.cache_tables")));
    return bridge->gc_allocate && bridge->gc_enter_blocking_from
        && program->relocate && program->detach && program->cache_tables;
}

static bool
bridge(jit_program_t *program, const n00bb_mir_link_t *link,
       uint32_t generation)
{
    program->gc_finalize = glue_address(link, "n00b_glue_gc_finalize",
                                        generation);
    program->ref_address_boxed = glue_address(link,
        "n00b_glue_ref_address_boxed", generation);
    program->ref_address_mut_boxed = glue_address(link,
        "n00b_glue_ref_address_mut_boxed", generation);
    program->section_bases = n00bb_jit_image_symbol(link->image,
        CORE_STRING_STATIC("n00b_abi_section_bases"));
    return program->gc_finalize && program->ref_address_boxed
        && program->ref_address_mut_boxed && program->section_bases;
}

static bool
describe_image(jit_program_t *program, const n00bb_mir_link_t *link)
{
    const n00b_abi_header_v1 *metadata = n00bb_jit_image_symbol(link->image,
        CORE_STRING_STATIC("n00b_abi_metadata"));
    if (!metadata) return false;
    program->descriptor = (n00b_abi_image_descriptor_v1){
        .descriptor_version = 1, .metadata = metadata,
        .metadata_bytes = metadata->total_extent,
    };
    return true;
}

static void
remember_definitions(jit_program_t *program, const n00bb_mir_link_t *link,
                     MIR_module_t first)
{
    for (MIR_module_t module = first; module;
         module = DLIST_NEXT(MIR_module_t, module))
        for (MIR_item_t item = DLIST_HEAD(MIR_item_t, module->items); item;
             item = DLIST_NEXT(MIR_item_t, item))
            if (item->item_type == MIR_func_item && item->export_p) {
                const char *name = item->u.func->name;
                remember(&program->functions,
                         core_string_borrow(name, strlen(name)), item->addr);
            }
    for (size_t i = 0; i < link->storage_count; i++) {
        const char *name = MIR_item_name(link->ctx, link->storage[i]);
        remember(&program->globals, core_string_borrow(name, strlen(name)),
                 link->storage[i]->addr);
    }
    const n00bb_linked_program_t *linked = link->linked;
    for (size_t i = 0; i < linked->global_count; i++)
        remember(&program->globals, linked->globals[i].native_name,
                 n00bb_jit_image_symbol(link->image,
                                        linked->globals[i].native_name));
}

typedef struct {
    const n00bb_mir_link_t *link;
    jit_program_t *program;
    MIR_module_t first;
} link_step_t;

static void
link_modules(void *opaque)
{
    link_step_t *step = opaque;
    const n00bb_mir_link_t *link = step->link;
    DLIST(MIR_module_t) *modules = MIR_get_module_list(link->ctx);
    MIR_module_t first = step->program->loaded
        ? DLIST_NEXT(MIR_module_t, step->program->loaded)
        : DLIST_HEAD(MIR_module_t, *modules);
    step->first = first;
    for (MIR_module_t module = first; module;
         module = DLIST_NEXT(MIR_module_t, module))
        MIR_load_module(link->ctx, module);
    for (size_t i = 0; !step->program->generation && i < link->root_count;
         i++) {
        void *address = function_address(link, link->root_functions[i]);
        if (address)
            MIR_load_external(link->ctx, link->root_aliases[i], address);
    }
    resolving = link;
    MIR_link(link->ctx, MIR_set_gen_interface, resolve);
    resolving = nullptr;
    step->program->loaded = DLIST_TAIL(MIR_module_t, *modules);
    remember_definitions(step->program, link, first);
}

n00bb_mir_session_t *
n00bb_mir_session_open(n00bb_jit_t *jit)
{
    jit_program_t *program = n00bb_mir_session(jit);
    if (program) return program;
    program = core_alloc(jit_program_t);
    *program = (jit_program_t){
        .ctx = MIR_init(), .jit = jit,
        .retained = core_list_new(retained_t),
    };
    core_dict_init_string(&program->functions);
    core_dict_init_string(&program->globals);
    core_dict_init_string(&program->shims);
    MIR_gen_init(program->ctx);
    n00bb_jit_retain(jit, program_free, program);
    active = program;
    return program;
}

bool
n00bb_mir_link(const n00bb_mir_link_t *link, core_diagnostics_t *diagnostics)
{
    jit_program_t *program = n00bb_mir_session_open(link->jit);
    bool first = !program->generation;
    n00bb_jit_retain(link->jit, image_free, link->image);
    core_string_t reason = {0};
    link_step_t step = {.link = link, .program = program};
    if (!n00bb_mir_guard(link_modules, &step, &reason)) {
        resolving = nullptr;
        if (step.first) remember_definitions(program, link, step.first);
        program->generation++;
        n00bb_mir_session_discard(program);
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "linking the MIR program", "%.*s", (int)reason.u8_bytes,
            reason.data);
        return false;
    }
    uint32_t generation = ++program->generation;
    const char *stage = "finding the runtime entry points";
    bool ok = !first || runtime_entry_points(program, link->jit);
    if (ok) {
        stage = "describing the ABI image";
        ok = describe_image(program, link);
    }
    if (ok) {
        stage = "building the function address table";
        ok = function_table(program, link);
    }
    if (ok) {
        stage = "finding the module initializers";
        ok = initializers(program, link, first);
    }
    if (ok && first) {
        stage = "connecting the runtime threads";
        ok = threads(program, link);
    }
    if (ok) {
        stage = "connecting the runtime bridge";
        ok = bridge(program, link, generation);
    }
    if (!ok) {
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "preparing the MIR program", "failed while %s", stage);
        return false;
    }
    n00bb_jit_set_entry(link->jit, program_entry);
    return true;
}

#endif
