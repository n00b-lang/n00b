#include "compiler_jit.h"

#include "compiler_object_io.h"
#include "diagnostics.h"
#include "toolchain.h"

#include "lib/alloc.h"
#include "lib/list.h"

#include <stdint.h>
#include <stdio.h>

#ifdef N00BB_HAVE_JIT

#include "jit_bridge.h"

#include <dlfcn.h>
#include <setjmp.h>
#include <signal.h>

typedef struct {
    void (*release)(void *);
    void *resource;
} jit_resource_t;

core_list_decl(jit_resource_t);

struct n00bb_jit_t {
    void *runtime;
    n00bb_jit_entry_t entry;
    core_list_t(jit_resource_t) resources;
    bool started;
    struct sigaction handlers[NSIG];
    stack_t alternate;
};

static jmp_buf *jit_exit_target;
static int64_t jit_exit_code;

n00bb_jit_t *
n00bb_jit_new(core_diagnostics_t *diagnostics)
{
    core_string_t library = n00bb_archive_path(
        CORE_STRING_STATIC(N00BB_JIT_RUNTIME_LIBRARY));
    if (!library.data) {
        n00bb_report(diagnostics, nullptr, N00B_DIAG_RUNTIME_LIBRARY_MISSING,
            (core_diag_location_t){}, N00B_TEXT_THE_N00B_RUNTIME_LIBRARY_IS,
            N00BB_ARGS(ARG_NATIVE(N00BB_JIT_RUNTIME_LIBRARY),
                       ARG_TEXT(n00bb_toolchain()->runtime)));
        n00bb_report_help(diagnostics,
            N00B_TEXT_REINSTALL_THE_TOOLCHAIN_OR_REBUILD, N00BB_NO_ARGS);
        return nullptr;
    }
    char *path = core_string_to_cstr(library);
    core_free(library.data);
    void *runtime = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!runtime)
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "loading the JIT runtime", "%s", dlerror());
    core_free(path);
    if (!runtime) return nullptr;
    n00bb_jit_t *jit = core_alloc(n00bb_jit_t);
    *jit = (n00bb_jit_t){
        .runtime = runtime,
        .resources = core_list_new(jit_resource_t),
    };
    return jit;
}

void
n00bb_jit_free(n00bb_jit_t *jit)
{
    if (!jit) return;
    for (size_t i = jit->resources.len; i > 0; i--)
        jit->resources.data[i - 1].release(jit->resources.data[i - 1].resource);
    core_list_free(jit->resources);
    dlclose(jit->runtime);
    core_free(jit);
}

void
n00bb_jit_retain(n00bb_jit_t *jit, void (*release)(void *), void *resource)
{
    core_list_push(jit->resources, ((jit_resource_t){release, resource}));
}

void *
n00bb_jit_lookup(n00bb_jit_t *jit, const char *name)
{
    void *address = dlsym(jit->runtime, name);
    return address ? address : dlsym(RTLD_DEFAULT, name);
}

struct n00b_jit_bridge *
n00bb_jit_bridge(n00bb_jit_t *jit)
{
    return dlsym(jit->runtime, "n00b_jit_bridge");
}

void
n00bb_jit_set_entry(n00bb_jit_t *jit, n00bb_jit_entry_t entry)
{
    jit->entry = entry;
}

static void
jit_exit(int64_t code)
{
    jit_exit_code = code;
    longjmp(*jit_exit_target, 1);
}

bool
n00bb_jit_run(n00bb_jit_t *jit, int argc, char **argv, int *status,
              core_diagnostics_t *diagnostics)
{
    void (**hook)(int64_t) = dlsym(jit->runtime, "n00b_comptime_exit");
    if (!jit->entry || !hook) {
        n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
            "running the JIT program", "the program has no %s",
            jit->entry ? "exit hook" : "entry point");
        return false;
    }
    *hook = jit_exit;
    struct sigaction handlers[NSIG];
    for (int i = 1; i < NSIG; i++) sigaction(i, nullptr, &handlers[i]);
    stack_t alternate;
    sigaltstack(nullptr, &alternate);
    if (jit->started) {
        for (int i = 1; i < NSIG; i++)
            sigaction(i, &jit->handlers[i], nullptr);
        sigaltstack(&jit->alternate, nullptr);
    }
    jmp_buf target;
    jit_exit_target = &target;
    fflush(stdout);
    fflush(stderr);
    if (!setjmp(target)) *status = jit->entry(argc, argv);
    else *status = (int)jit_exit_code;
    jit_exit_target = nullptr;
    *hook = nullptr;
    for (int i = 1; i < NSIG; i++) sigaction(i, nullptr, &jit->handlers[i]);
    sigaltstack(nullptr, &jit->alternate);
    jit->started = true;
    sigaltstack(&alternate, nullptr);
    for (int i = 1; i < NSIG; i++) sigaction(i, &handlers[i], nullptr);
    return true;
}

#else

n00bb_jit_t *
n00bb_jit_new(core_diagnostics_t *diagnostics)
{
    n00bb_internal_error(diagnostics, nullptr, (core_diag_location_t){},
        "starting the JIT", "this toolchain was built without MIR");
    return nullptr;
}

void
n00bb_jit_free(n00bb_jit_t *jit)
{
    (void)jit;
}

void
n00bb_jit_retain(n00bb_jit_t *jit, void (*release)(void *), void *resource)
{
    (void)jit;
    release(resource);
}

void *
n00bb_jit_lookup(n00bb_jit_t *jit, const char *name)
{
    (void)jit, (void)name;
    return nullptr;
}

struct n00b_jit_bridge *
n00bb_jit_bridge(n00bb_jit_t *jit)
{
    (void)jit;
    return nullptr;
}

void
n00bb_jit_set_entry(n00bb_jit_t *jit, n00bb_jit_entry_t entry)
{
    (void)jit, (void)entry;
}

bool
n00bb_jit_run(n00bb_jit_t *jit, int argc, char **argv, int *status,
              core_diagnostics_t *diagnostics)
{
    (void)jit, (void)argc, (void)argv, (void)status, (void)diagnostics;
    return false;
}

#endif
