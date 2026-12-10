#include "mir_link.h"

#ifdef N00BB_HAVE_JIT

#include "diagnostics.h"
#include "n00b-abi-v1.h"
#include "runtime_panic.h"

#include "lib/alloc.h"

#include <mir-gen.h>

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

typedef void (*hook_t)(void);

typedef struct {
    MIR_context_t ctx;
    n00bb_jit_image_t *image;
    n00b_abi_image_descriptor_v1 descriptor;
    const void **functions;
    uint32_t function_count;
    hook_t *initializers;
    size_t initializer_count;
    n00b_jit_tls_key_t *thread_keys;
    uint8_t *thread_template;
    void (*save_args)(int32_t argc, char **argv);
    uint32_t (*register_image)(const n00b_abi_image_descriptor_v1 *image,
                               uint64_t *generation, void *error);
    int32_t (*bind_functions)(const void *const *addresses, uint32_t count);
    void (*set_start_hook)(hook_t hook);
    void (*set_exit_hook)(hook_t hook);
    void (*fail)(uint32_t kind, uint64_t value);
    hook_t relocate;
    hook_t detach;
} jit_program_t;

static jit_program_t *active;
static const n00bb_mir_link_t *resolving;

static void
program_free(void *opaque)
{
    jit_program_t *program = opaque;
    if (active == program) active = nullptr;
    MIR_gen_finish(program->ctx);
    MIR_finish(program->ctx);
    n00bb_jit_image_free(program->image);
    core_free(program->functions);
    core_free(program->initializers);
    core_free(program->thread_keys);
    core_free(program->thread_template);
    core_free(program);
}

static int
program_entry(int argc, char **argv)
{
    jit_program_t *program = active;
    program->save_args(argc, argv);
    if (program->register_image(&program->descriptor, nullptr, nullptr)
        || program->bind_functions(program->functions,
                                   program->function_count))
        program->fail(N00BB_FAILURE_INVARIANT,
                      N00BB_INVARIANT_METADATA_REJECTED);
    program->set_start_hook(program->relocate);
    program->set_exit_hook(program->detach);
    program->relocate();
    for (size_t i = 0; i < program->initializer_count; i++)
        program->initializers[i]();
    return 0;
}

static void *
resolve(const char *name)
{
    void *found = n00bb_jit_image_symbol(resolving->image,
        core_string_borrow(name, strlen(name)));
    if (!found) found = n00bb_jit_lookup(resolving->jit, name);
    if (!found) found = dlsym(RTLD_DEFAULT, name);
    return found;
}

static void *
function_address(const n00bb_mir_link_t *link, ir_func_t *function)
{
    MIR_item_t item = n00bb_mir_lower_item(link->lower, function);
    return item ? item->addr : nullptr;
}

static void *
root_address(const n00bb_mir_link_t *link, const char *alias)
{
    return function_address(link, link->native_root(link->context, alias));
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
    core_string_t reason = {0};
    bool ok = n00bb_mir_lower_dispatcher(link->lower, name, finalizer,
                                         indices, functions, count, &reason);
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
    MIR_new_module(link->ctx, "n00b_glue");
    bool ok = dispatcher(link, "n00b_gc_finalize", true, linked->finalizers,
                         linked->finalizer_count, diagnostics)
        && dispatcher(link, "n00bb_ref_address_boxed", false,
                      linked->boxed_addresses, linked->boxed_address_count,
                      diagnostics)
        && dispatcher(link, "n00bb_ref_address_mut_boxed", false,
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
    program->bind_functions = n00bb_jit_lookup(jit,
        "n00b_abi_v1_bind_runtime_function_addresses");
    program->set_start_hook = n00bb_jit_lookup(jit,
        "n00b_os_set_thread_start_hook");
    program->set_exit_hook = n00bb_jit_lookup(jit,
        "n00b_os_set_thread_exit_hook");
    program->fail = n00bb_jit_lookup(jit, "n00bb_runtime_fail");
    return program->save_args && program->register_image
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
    program->functions = core_alloc_array(const void *, count);
    program->function_count = count;
    for (size_t i = 0; i < linked->function_count; i++)
        program->functions[linked->functions[i].index] =
            function_address(link, linked->functions[i].function);
    return true;
}

static bool
initializers(jit_program_t *program, const n00bb_mir_link_t *link)
{
    program->initializers = core_alloc_array(hook_t,
        link->initializer_count ? link->initializer_count : 1);
    for (size_t i = 0; i < link->initializer_count; i++) {
        ir_func_t *function = link->function_named(link->context,
                                                   link->initializers[i]);
        program->initializers[i] = (hook_t)function_address(link, function);
        if (!program->initializers[i]) return false;
    }
    program->initializer_count = link->initializer_count;
    return true;
}

static bool
bridge(jit_program_t *program, const n00bb_mir_link_t *link)
{
    n00b_jit_bridge_t *bridge = n00bb_jit_bridge(link->jit);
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
    if (!bridge) return false;
    bridge->gc_allocate = root_address(link, "n00b_gc_allocate");
    bridge->gc_enter_blocking_from = root_address(link,
        "n00b_gc_enter_blocking_from");
    bridge->section_bases = n00bb_jit_image_symbol(link->image,
        CORE_STRING_STATIC("n00b_abi_section_bases"));
    bridge->tls_size = size;
    bridge->tls_template = program->thread_template;
    bridge->tls_keys = program->thread_keys;
    bridge->tls_key_count = link->thread_key_count;
    program->relocate = (hook_t)root_address(link, "n00b_abi_tls_relocate");
    program->detach = (hook_t)root_address(link, "n00b_gc_detach_thread");
    return bridge->gc_allocate && bridge->gc_enter_blocking_from
        && bridge->section_bases && program->relocate && program->detach;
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
link_modules(void *opaque)
{
    const n00bb_mir_link_t *link = opaque;
    DLIST(MIR_module_t) *modules = MIR_get_module_list(link->ctx);
    for (MIR_module_t module = DLIST_HEAD(MIR_module_t, *modules); module;
         module = DLIST_NEXT(MIR_module_t, module))
        MIR_load_module(link->ctx, module);
    for (size_t i = 0; i < link->root_count; i++) {
        void *address = function_address(link, link->root_functions[i]);
        if (address)
            MIR_load_external(link->ctx, link->root_aliases[i], address);
    }
    resolving = link;
    MIR_link(link->ctx, MIR_set_gen_interface, resolve);
    resolving = nullptr;
}

bool
n00bb_mir_link(const n00bb_mir_link_t *link, core_diagnostics_t *diagnostics)
{
    core_string_t reason = {0};
    MIR_gen_init(link->ctx);
    if (!n00bb_mir_guard(link_modules, (void *)link, &reason)) {
        resolving = nullptr;
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "linking the MIR program", "%.*s", (int)reason.u8_bytes,
            reason.data);
        n00bb_jit_image_free(link->image);
        return false;
    }
    jit_program_t *program = core_alloc(jit_program_t);
    program->ctx = link->ctx;
    program->image = link->image;
    const char *stage = "finding the runtime entry points";
    bool ok = runtime_entry_points(program, link->jit);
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
        ok = initializers(program, link);
    }
    if (ok) {
        stage = "connecting the runtime bridge";
        ok = bridge(program, link);
    }
    n00bb_jit_retain(link->jit, program_free, program);
    if (!ok) {
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "preparing the MIR program", "failed while %s", stage);
        return false;
    }
    active = program;
    n00bb_jit_set_entry(link->jit, program_entry);
    return true;
}

#endif
