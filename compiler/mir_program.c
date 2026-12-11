#include "mir_program.h"

#include "cached_body.h"
#include "compiler_abi_driver.h"
#include "comptime.h"
#include "compiler_ffi.h"
#include "compiler_native_roots.h"
#include "compiler_object_io.h"
#include "runtime_native_roots.h"
#include "builtin_abi.h"
#include "jit_bridge.h"
#include "diagnostics.h"

#include "lib/alloc.h"
#include "lib/buffer.h"
#include "lib/dict.h"
#include "lib/list.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef N00BB_HAVE_JIT

#include "jit_image.h"
#include "mir_link.h"
#include "mir_lower.h"

#include "ir/layout.h"

#include <c2mir/c2mir.h>
#include <mir-gen.h>

#include <dlfcn.h>

typedef ir_module_t *ir_module_ptr_t;
core_list_decl(ir_module_ptr_t);
core_list_decl(n00b_jit_tls_key_t);
core_list_decl(MIR_item_t);

typedef struct {
    MIR_context_t ctx;
    n00bb_linked_program_t linked;
    core_dict_t globals;
    core_dict_t queued;
    core_list_t(n00bb_ir_func_ptr_t) functions;
    core_dict_t modules;
    core_list_t(ir_module_ptr_t) module_list;
    n00bb_jit_t *jit;
    n00bb_ffi_t *ffi;
    n00bb_jit_image_t *image;
    void *runtime;
    core_list_t(core_string_t) provided;
    core_dict_t thread_offsets;
    core_dict_t constant_modules;
    core_list_t(n00b_jit_tls_key_t) thread_keys;
    uint64_t thread_size;
    n00bb_mir_session_t *session;
    core_list_t(MIR_item_t) storage;
} program_t;

typedef struct {
    core_string_t reason;
    size_t count;
    core_string_t example;
} reason_count_t;

core_list_decl(reason_count_t);

static core_string_t
borrowed(const char *text)
{
    return core_string_borrow(text, strlen(text));
}

static void queue(program_t *program, ir_func_t *function);

static n00bb_mir_session_t *
earlier(const program_t *program)
{
    return program->session
        && n00bb_mir_session_generation(program->session)
        ? program->session : nullptr;
}

static ir_func_t *
definition(void *context, ir_func_t *function)
{
    (void)context;
    return n00bb_cached_body(function);
}

static bool
type_index(void *context, ir_module_t *module, th_type *type, uint32_t *index)
{
    program_t *program = context;
    *index = 0;
    if (th_is_nil(th_resolve(type))) return true;
    uint64_t hash = th_hash(ir_module_types(module), type);
    for (size_t i = 0; i < program->linked.type_index_count; i++)
        if (program->linked.type_indices[i].typehash == hash) {
            *index = program->linked.type_indices[i].index;
            return *index && *index < (1u << 31);
        }
    return false;
}

static ir_func_t *
function_named(void *context, core_string_t qualified)
{
    program_t *program = context;
    for (size_t i = 0; i < program->module_list.len; i++) {
        ir_module_t *module = program->module_list.data[i];
        core_string_t name = ir_module_name(module);
        if (qualified.u8_bytes <= name.u8_bytes + 1
            || memcmp(qualified.data, name.data, name.u8_bytes)
            || qualified.data[name.u8_bytes] != '.') continue;
        core_string_t short_name = core_string_slice(qualified,
            name.u8_bytes + 1, qualified.u8_bytes - name.u8_bytes - 1);
        ir_func_t *function = ir_func_find(module, short_name);
        if (!function) continue;
        queue(program, function);
        return function;
    }
    return nullptr;
}

static const n00bb_runtime_native_root_t *
root_named(core_string_t alias)
{
    size_t builtin = n00bb_runtime_native_root_count;
    size_t total = builtin + n00bb_native_root_registered_count();
    for (size_t i = 0; i < total; i++) {
        const n00bb_runtime_native_root_t *root = i < builtin
            ? &n00bb_runtime_native_roots[i]
            : n00bb_native_root_registered_at(i - builtin);
        if (root->c_alias && core_string_eq(alias, borrowed(root->c_alias)))
            return root;
    }
    return nullptr;
}

static ir_func_t *
native_root(void *context, const char *alias)
{
    const n00bb_runtime_native_root_t *root = root_named(borrowed(alias));
    return root ? function_named(context, borrowed(root->qualified_name))
                : nullptr;
}

static int
native(void *context, core_string_t name, ir_func_t **function)
{
    program_t *program = context;
    const n00bb_runtime_native_root_t *root = root_named(name);
    if (root) {
        *function = function_named(program,
                                   borrowed(root->qualified_name));
        return *function ? N00BB_MIR_NATIVE_FUNCTION
                         : N00BB_MIR_NATIVE_UNKNOWN;
    }
    *function = function_named(program, name);
    if (*function) return N00BB_MIR_NATIVE_FUNCTION;
    n00bb_ffi_symbol_t declared;
    if (n00bb_ffi_declared_symbol(name, &declared)) {
        for (size_t i = 0; i < program->provided.len; i++)
            if (core_string_eq(program->provided.data[i], name))
                return N00BB_MIR_NATIVE_C;
        core_list_push(program->provided, core_string_dup(name));
        return N00BB_MIR_NATIVE_C;
    }
    char *symbol = core_string_to_cstr(name);
    void *found = program->jit ? n00bb_jit_lookup(program->jit, symbol)
        : program->runtime ? dlsym(program->runtime, symbol) : nullptr;
    if (!found) found = dlsym(RTLD_DEFAULT, symbol);
    core_free(symbol);
    return found ? N00BB_MIR_NATIVE_C : N00BB_MIR_NATIVE_UNKNOWN;
}

static bool
linked(void *context, core_string_t symbol)
{
    program_t *program = context;
    return earlier(program)
        && n00bb_mir_session_defines(earlier(program), symbol);
}

static bool
linked_before(program_t *program, n00bb_mir_lower_t *lower,
              ir_func_t *function)
{
    return linked(program, n00bb_mir_function_symbol(lower, function));
}

static const ir_final_layout_t *
layout_anywhere(void *context, th_type *type)
{
    program_t *program = context;
    for (size_t i = 0; i < program->module_list.len; i++) {
        ir_module_t *module = program->module_list.data[i];
        const ir_final_layout_t *layout = ir_layout_final(module, type,
            ir_module_target(module));
        if (layout) return layout;
    }
    return nullptr;
}

static bool
runtime_constants(void *context, ir_module_t *module)
{
    program_t *program = context;
    bool found = false;
    core_dict_get(&program->constant_modules, module, &found);
    return found;
}

static ir_global_t *
global_named(void *context, core_string_t qualified)
{
    program_t *program = context;
    for (size_t i = 0; i < program->module_list.len; i++) {
        ir_global_t *global = ir_global_find(program->module_list.data[i],
                                             qualified);
        if (global && !global->is_extern) return global;
    }
    return nullptr;
}

static const n00bb_llvm_global_binding_t *
binding_of(const program_t *program, const ir_global_t *global)
{
    for (size_t i = 0; i < program->linked.global_count; i++)
        if (program->linked.globals[i].global == global)
            return &program->linked.globals[i];
    return nullptr;
}

static bool
bound_threads(program_t *program, core_string_t *missing)
{
    for (size_t i = 0; i < program->linked.global_count; i++) {
        const n00bb_llvm_global_binding_t *binding =
            &program->linked.globals[i];
        if (ir_global_storage_duration(binding->global)
            != IR_STORAGE_DURATION_THREAD) continue;
        uint64_t offset = 0;
        if (earlier(program)
            ? !n00bb_mir_session_thread_offset(earlier(program),
                                               binding->storage_key, &offset)
            : !n00bb_jit_image_thread_symbol(program->image,
                                             binding->native_name, &offset)) {
            *missing = binding->native_name;
            return false;
        }
        core_dict_put(&program->thread_offsets, (void *)binding->global,
                      (void *)(uintptr_t)(offset + 1));
        core_list_push(program->thread_keys, ((n00b_jit_tls_key_t){
            .key = binding->storage_key, .offset = offset,
        }));
    }
    return true;
}

static bool
thread_offset(void *context, ir_global_t *global, uint64_t *offset)
{
    program_t *program = context;
    bool found = false;
    uint64_t slot = (uint64_t)(uintptr_t)core_dict_get(
        &program->thread_offsets, global, &found);
    if (found) {
        *offset = slot - 1;
        return true;
    }
    ir_module_t *module = global->owner;
    const ir_final_layout_t *layout = ir_layout_final_visible(module,
        global->type, ir_module_target(module));
    uint64_t stride = 0;
    if (global->is_extern || !layout
        || !ir_layout_final_stride_bits(layout, &stride)) return false;
    core_string_t module_name = ir_module_name(module);
    core_string_t name = global->name;
    if (name.u8_bytes > module_name.u8_bytes + 1
        && !memcmp(name.data, module_name.data, module_name.u8_bytes)
        && name.data[module_name.u8_bytes] == '.')
        name = core_string_slice(name, module_name.u8_bytes + 1,
            name.u8_bytes - module_name.u8_bytes - 1);
    uint64_t key = n00b_abi_storage_key((const uint8_t *)module_name.data,
        module_name.u8_bytes, (const uint8_t *)name.data, name.u8_bytes);
    if (earlier(program)) {
        if (!n00bb_mir_session_thread_offset(earlier(program), key, offset))
            return false;
    }
    else {
        uint64_t align = layout->alignment_bytes ? layout->alignment_bytes
                                                 : 1;
        *offset = (program->thread_size + align - 1) / align * align;
        program->thread_size = *offset + (stride / 8 ? stride / 8 : 1);
        core_list_push(program->thread_keys, ((n00b_jit_tls_key_t){
            .key = key, .offset = *offset,
        }));
    }
    core_dict_put(&program->thread_offsets, global,
                  (void *)(uintptr_t)(*offset + 1));
    return true;
}

static MIR_item_t
global_item(void *context, ir_global_t *global)
{
    program_t *program = context;
    ir_global_t *identity = ir_global_identity(global);
    if (identity) global = identity;
    bool found = false;
    MIR_item_t item = core_dict_get(&program->globals, global, &found);
    if (found) return item;
    const n00bb_llvm_global_binding_t *binding = binding_of(program, global);
    core_buffer_t name = {0};
    core_buffer_append_string(&name, ir_module_name(global->owner));
    core_buffer_putc(&name, '.');
    core_buffer_append_string(&name, global->name);
    char *symbol = core_string_to_cstr(binding ? binding->native_name
        : global->is_extern ? global->name : core_buffer_string(&name));
    core_buffer_release(&name);
    bool initialized = global->has_static_initializer
        && (!global->static_initializer
            || global->static_initializer->kind != IR_GLOBAL_INIT_NIL);
    if (global->is_extern || binding || (earlier(program) && !initialized
            && n00bb_mir_session_stores(earlier(program), borrowed(symbol)))) {
        item = MIR_new_import(program->ctx, symbol);
    }
    else if (!initialized) {
        ir_module_t *module = global->owner;
        const ir_final_layout_t *layout = ir_layout_final_visible(module,
            global->type, ir_module_target(module));
        uint64_t stride = 0;
        if (layout && ir_layout_final_stride_bits(layout, &stride))
            item = MIR_new_bss(program->ctx, symbol,
                               stride / 8 ? stride / 8 : 1);
        if (item) core_list_push(program->storage, item);
    }
    core_free(symbol);
    core_dict_put(&program->globals, global, item);
    return item;
}

static void
note_module(program_t *program, ir_module_t *module)
{
    bool found = false;
    core_dict_get(&program->modules, module, &found);
    if (found || !module) return;
    core_dict_put(&program->modules, module, module);
    core_list_push(program->module_list, module);
}

static void
queue(program_t *program, ir_func_t *function)
{
    if (function) note_module(program, function->owner);
    function = n00bb_cached_body(function);
    if (function) note_module(program, function->owner);
    if (!function || !function->n_blocks) return;
    bool found = false;
    core_dict_get(&program->queued, function, &found);
    if (found) return;
    core_dict_put(&program->queued, function, function);
    core_list_push(program->functions, function);
}

static core_string_t
reason_key(core_string_t reason)
{
    for (size_t i = 0; i + 1 < reason.u8_bytes; i++)
        if (reason.data[i] == ':' && reason.data[i + 1] == ' ')
            return core_string_slice(reason, i + 2, reason.u8_bytes - i - 2);
    return reason;
}

static void
count_reason(core_list_t(reason_count_t) *counts, core_string_t reason)
{
    core_string_t key = reason_key(reason);
    for (size_t i = 0; i < counts->len; i++)
        if (core_string_eq(counts->data[i].reason, key)) {
            counts->data[i].count++;
            return;
        }
    core_list_push(*counts, ((reason_count_t){
        .reason = core_string_dup(key), .count = 1,
        .example = core_string_dup(reason),
    }));
}

static int
by_count(const void *left, const void *right)
{
    const reason_count_t *a = left, *b = right;
    return a->count < b->count ? 1 : a->count > b->count ? -1 : 0;
}

static void
print_report(const core_list_t(reason_count_t) *counts, size_t lowered,
             size_t total)
{
    fprintf(stderr, "MIR: lowered %zu of %zu functions\n", lowered, total);
    for (size_t i = 0; i < counts->len; i++)
        fprintf(stderr, "MIR: %6zu  %.*s\n         e.g. %.*s\n",
                counts->data[i].count,
                (int)counts->data[i].reason.u8_bytes,
                counts->data[i].reason.data,
                (int)counts->data[i].example.u8_bytes,
                counts->data[i].example.data);
}

typedef struct {
    MIR_context_t ctx;
    size_t compiled;
    n00bb_mir_session_t *session;
} shim_compile_t;

static int
shim_getc(void *data)
{
    return fgetc(data);
}

static bool
compile_shim(void *context, core_string_t source,
             const core_string_t *includes, size_t include_count)
{
    shim_compile_t *shims = context;
    size_t name = source.u8_bytes;
    while (name && source.data[name - 1] != '/') name--;
    if (shims->session && !n00bb_mir_session_new_shim(shims->session,
            core_string_slice(source, name, source.u8_bytes - name)))
        return true;
    char *path = core_string_to_cstr(source);
    const char **directories = core_alloc_array(const char *,
                                                include_count + 1);
    for (size_t i = 0; i < include_count; i++)
        directories[i] = core_string_to_cstr(includes[i]);
    FILE *file = path ? fopen(path, "r") : nullptr;
    struct c2mir_options options = {
        .message_file = stderr, .module_num = shims->compiled++,
        .include_dirs_num = include_count, .include_dirs = directories,
    };
    bool ok = file && c2mir_compile(shims->ctx, &options, shim_getc, file,
                                    path, nullptr);
    if (file) fclose(file);
    for (size_t i = 0; i < include_count; i++)
        core_free((char *)directories[i]);
    core_free(directories);
    core_free(path);
    return ok;
}

static bool
compile_shims(program_t *program, core_diagnostics_t *diagnostics)
{
    if (!program->ffi) return true;
    n00bb_ffi_select(program->ffi, program->provided.data,
                     program->provided.len);
    shim_compile_t shims = {.ctx = program->ctx,
                            .session = program->session};
    c2mir_init(program->ctx);
    bool ok = n00bb_ffi_visit_shims(program->ffi, compile_shim, &shims);
    c2mir_finish(program->ctx);
    if (!ok)
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "compiling the program's C shims",
            "the MIR C compiler rejected a generated FFI shim");
    return ok;
}

static bool
link_program(program_t *program, n00bb_mir_lower_t *lower,
             n00bb_link_analysis_t *analysis,
             core_diagnostics_t *diagnostics)
{
    size_t count = analysis->initializer_order.len;
    core_string_t *names = core_alloc_array(core_string_t, count + 1);
    size_t initializer_count = 0;
    size_t roots = n00bb_runtime_native_root_count
        + n00bb_native_root_registered_count();
    const char **aliases = core_alloc_array(const char *, roots + 1);
    ir_func_t **functions = core_alloc_array(ir_func_t *, roots + 1);
    size_t root_count = 0;
    for (size_t i = 0; i < roots; i++) {
        const n00bb_runtime_native_root_t *root =
            i < n00bb_runtime_native_root_count
            ? &n00bb_runtime_native_roots[i]
            : n00bb_native_root_registered_at(
                i - n00bb_runtime_native_root_count);
        ir_func_t *function = root->c_alias
            ? function_named(program, borrowed(root->qualified_name))
            : nullptr;
        if (!function) continue;
        aliases[root_count] = root->c_alias;
        functions[root_count++] = function;
    }
    n00bb_mir_link_t link = {
        .ctx = program->ctx, .lower = lower, .jit = program->jit,
        .image = program->image, .linked = &program->linked,
        .initializers = names, .function_named = function_named,
        .native_root = native_root, .context = program,
        .root_aliases = aliases, .root_functions = functions,
        .root_count = root_count,
        .thread_keys = program->thread_keys.data,
        .thread_key_count = program->thread_keys.len,
        .thread_size = program->thread_size,
        .storage = program->storage.data,
        .storage_count = program->storage.len,
    };
    bool ok = n00bb_program_initializers(analysis,
            analysis->initializer_order.data, count, names,
            &initializer_count, diagnostics)
        && compile_shims(program, diagnostics)
        && n00bb_mir_link_glue(&link, diagnostics);
    link.initializer_count = initializer_count;
    bool linked = ok && n00bb_mir_link(&link, diagnostics);
    for (size_t i = 0; i <= count; i++) core_free(names[i].data);
    core_free(names);
    core_free(aliases);
    core_free(functions);
    if (!ok) {
        if (program->session) n00bb_mir_session_discard(program->session);
        else MIR_finish(program->ctx);
        n00bb_jit_image_free(program->image);
    }
    return linked;
}

bool
n00bb_mir_build_program(core_link_unit_t *link,
                        n00bb_link_analysis_t *analysis, n00bb_jit_t *jit,
                        n00bb_ffi_t *ffi, bool report,
                        core_diagnostics_t *diagnostics)
{
    program_t program = {
        .functions = core_list_new(n00bb_ir_func_ptr_t),
        .jit = jit, .ffi = ffi,
    };
    if (!jit) {
        core_string_t library = n00bb_archive_path(
            CORE_STRING_STATIC(N00BB_JIT_RUNTIME_LIBRARY));
        char *path = library.data ? core_string_to_cstr(library) : nullptr;
        program.runtime = path ? dlopen(path, RTLD_LAZY | RTLD_LOCAL)
                               : nullptr;
        core_free(path);
        core_free(library.data);
    }
    if (!n00bb_link_program(link, analysis,
            analysis->initializer_order.data, analysis->initializer_order.len,
            &program.linked, diagnostics)) {
        core_list_free(program.functions);
        return false;
    }
    core_string_t failure = {0};
    program.image = n00bb_jit_image_load(analysis->target.object_format,
        program.linked.object, program.linked.object_bytes, &failure);
    if (!program.image) {
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "loading the program's ABI image", "%.*s",
            (int)failure.u8_bytes, failure.data);
        n00bb_linked_program_release(&program.linked);
        core_list_free(program.functions);
        if (program.runtime) dlclose(program.runtime);
        return false;
    }
    n00bb_jit_image_thread_template(program.image, &program.thread_size);
    program.session = jit ? n00bb_mir_session_open(jit) : nullptr;
    program.ctx = program.session
        ? n00bb_mir_session_context(program.session) : MIR_init();
    program.storage = core_list_new(MIR_item_t);
    core_dict_init(&program.globals, nullptr, nullptr);
    core_dict_init(&program.queued, nullptr, nullptr);
    core_dict_init(&program.modules, nullptr, nullptr);
    core_dict_init(&program.thread_offsets, nullptr, nullptr);
    core_dict_init(&program.constant_modules, nullptr, nullptr);
    for (size_t i = 0; i < analysis->initializer_order.len; i++) {
        core_translation_unit_t *unit = analysis->initializer_order.data[i];
        n00bb_tu_state_t *state = tu_state(unit);
        if (state && state->ir_module && !state->interface_module
            && n00bb_comptime_needed(unit))
            core_dict_put(&program.constant_modules, state->ir_module,
                          state->ir_module);
    }
    program.thread_keys = core_list_new(n00b_jit_tls_key_t);
    program.provided = core_list_new(core_string_t);
    program.module_list = core_list_new(ir_module_ptr_t);
    for (size_t i = 0; i < analysis->emitted_functions.len; i++)
        queue(&program, analysis->emitted_functions.data[i]);
    for (size_t i = 0; i < analysis->cached_functions.len; i++)
        queue(&program, analysis->cached_functions.data[i]);
    core_string_t missing = {0};
    if (!bound_threads(&program, &missing))
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "placing thread-local storage",
            "the ABI image has no thread storage for %.*s",
            (int)missing.u8_bytes, missing.data);
    n00bb_mir_hooks_t hooks = {
        .context = &program, .definition = definition, .global = global_item,
        .type_index = type_index, .function_named = function_named,
        .global_named = global_named, .native = native,
        .thread_offset = thread_offset, .layout = layout_anywhere,
        .runtime_constants = runtime_constants, .linked = linked,
    };
    n00bb_mir_lower_t *lower = n00bb_mir_lower_new(program.ctx, &hooks);
    char module_name[32] = "n00b";
    if (earlier(&program))
        snprintf(module_name, sizeof module_name, "n00b_%u",
                 n00bb_mir_session_generation(program.session) + 1);
    MIR_new_module(program.ctx, module_name);
    core_list_t(reason_count_t) counts = core_list_new(reason_count_t);
    size_t lowered = 0;
    core_string_t first = {0};
    for (size_t i = 0; i < program.functions.len; i++) {
        core_string_t reason = {0};
        if (linked_before(&program, lower, program.functions.data[i])
            || n00bb_mir_lower_check(lower, program.functions.data[i],
                                     &reason)) {
            lowered++;
            continue;
        }
        if (!first.data) first = core_string_dup(reason);
        count_reason(&counts, reason);
    }
    for (size_t i = 0; lowered == program.functions.len
         && i < program.functions.len; i++) {
        core_string_t reason = {0};
        if (linked_before(&program, lower, program.functions.data[i])
            || n00bb_mir_lower_function(lower, program.functions.data[i],
                                        &reason)) continue;
        lowered--;
        if (!first.data) first = core_string_dup(reason);
        count_reason(&counts, reason);
    }
    qsort(counts.data, counts.len, sizeof(*counts.data), by_count);
    if (report) print_report(&counts, lowered, program.functions.len);
    bool ok = lowered == program.functions.len;
    if (!ok)
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "lowering the program to MIR",
            "the MIR backend cannot lower %zu of %zu functions yet; the "
            "first is %.*s (pass --dev-mir-report for a summary)",
            program.functions.len - lowered, program.functions.len,
            (int)first.u8_bytes, first.data);
    MIR_finish_module(program.ctx);
    bool handed = ok && jit && !core_diagnostics_failed(diagnostics);
    bool linked = handed
        && link_program(&program, lower, analysis, diagnostics);
    ok = ok && (!jit || linked);
    for (size_t i = 0; i < counts.len; i++) {
        core_free(counts.data[i].reason.data);
        core_free(counts.data[i].example.data);
    }
    core_list_free(counts);
    core_free(first.data);
    n00bb_mir_lower_free(lower);
    if (!handed) {
        if (program.session) n00bb_mir_session_discard(program.session);
        else MIR_finish(program.ctx);
        n00bb_jit_image_free(program.image);
    }
    core_list_free(program.storage);
    core_dict_free(&program.globals);
    core_dict_free(&program.queued);
    core_dict_free(&program.modules);
    core_dict_free(&program.thread_offsets);
    core_dict_free(&program.constant_modules);
    core_list_free(program.thread_keys);
    for (size_t i = 0; i < program.provided.len; i++)
        core_free(program.provided.data[i].data);
    core_list_free(program.provided);
    core_list_free(program.module_list);
    core_list_free(program.functions);
    n00bb_linked_program_release(&program.linked);
    if (program.runtime) dlclose(program.runtime);
    return ok;
}

uint32_t
n00bb_mir_generation(n00bb_jit_t *jit)
{
    n00bb_mir_session_t *session = jit ? n00bb_mir_session(jit) : nullptr;
    return session ? n00bb_mir_session_generation(session) : 0;
}

#else

uint32_t
n00bb_mir_generation(n00bb_jit_t *jit)
{
    (void)jit;
    return 0;
}

bool
n00bb_mir_build_program(core_link_unit_t *link,
                        n00bb_link_analysis_t *analysis, n00bb_jit_t *jit,
                        n00bb_ffi_t *ffi, bool report,
                        core_diagnostics_t *diagnostics)
{
    (void)link, (void)analysis, (void)jit, (void)ffi, (void)report;
    n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
        "lowering the program to MIR",
        "this toolchain was built without MIR");
    return false;
}

#endif
