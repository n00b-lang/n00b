#pragma once

#include "diag/diagnostics.h"
#include "lib/string.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct n00bb_jit_t n00bb_jit_t;
struct n00b_jit_bridge;
typedef int (*n00bb_jit_entry_t)(int argc, char **argv);

n00bb_jit_t *n00bb_jit_new(core_diagnostics_t *diagnostics);
void n00bb_jit_free(n00bb_jit_t *jit);
void *n00bb_jit_lookup(n00bb_jit_t *jit, const char *name);
struct n00b_jit_bridge *n00bb_jit_bridge(n00bb_jit_t *jit);
void n00bb_jit_set_entry(n00bb_jit_t *jit, n00bb_jit_entry_t entry);
void n00bb_jit_retain(n00bb_jit_t *jit, void (*release)(void *),
                      void *resource);
bool n00bb_jit_run(n00bb_jit_t *jit, int argc, char **argv, int *status,
                   core_diagnostics_t *diagnostics);
