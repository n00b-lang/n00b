#pragma once

#include "lib/string.h"

#include <stdbool.h>

typedef enum {
    N00BB_BACKEND_LLVM,
    N00BB_BACKEND_MIR,
} n00bb_backend_kind_t;

typedef enum {
    N00BB_BACKEND_FOR_BUILD,
    N00BB_BACKEND_FOR_REPL,
} n00bb_backend_use_t;

typedef struct {
    n00bb_backend_kind_t kind;
    core_string_t name;
    bool writes_executables;
    bool runs_in_process;
} n00bb_backend_t;

const n00bb_backend_t *n00bb_backend(n00bb_backend_kind_t kind);
const n00bb_backend_t *n00bb_backend_select(n00bb_backend_use_t use);
bool n00bb_backend_available(const n00bb_backend_t *backend);
