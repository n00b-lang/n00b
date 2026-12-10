#include "backend.h"
#include "config.h"

static const n00bb_backend_t backends[] = {
    [N00BB_BACKEND_LLVM] = {
        .kind = N00BB_BACKEND_LLVM,
        .name = CORE_STRING_STATIC("llvm"),
        .writes_executables = true,
    },
    [N00BB_BACKEND_MIR] = {
        .kind = N00BB_BACKEND_MIR,
        .name = CORE_STRING_STATIC("mir"),
        .runs_in_process = true,
    },
};

const n00bb_backend_t *
n00bb_backend(n00bb_backend_kind_t kind)
{
    return &backends[kind];
}

bool
n00bb_backend_available(const n00bb_backend_t *backend)
{
#ifdef N00BB_HAVE_JIT
    return backend != nullptr;
#else
    return backend && !backend->runs_in_process;
#endif
}

const n00bb_backend_t *
n00bb_backend_select(n00bb_backend_use_t use)
{
    core_string_t chosen = n00bb_setting_string(N00BB_KEY_BUILD_BACKEND);
    for (size_t i = 0; i < sizeof(backends) / sizeof(backends[0]); i++)
        if (core_string_eq(chosen, backends[i].name)) return &backends[i];
    const n00bb_backend_t *mir = n00bb_backend(N00BB_BACKEND_MIR);
    return use == N00BB_BACKEND_FOR_REPL && n00bb_backend_available(mir)
        ? mir : n00bb_backend(N00BB_BACKEND_LLVM);
}
