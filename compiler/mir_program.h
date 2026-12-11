#pragma once

#include "compiler_ffi.h"
#include "compiler_jit.h"
#include "compiler_link.h"

#include "diag/diagnostics.h"

#include <stdbool.h>

bool n00bb_mir_build_program(core_link_unit_t *link,
                             n00bb_link_analysis_t *analysis,
                             n00bb_jit_t *jit, n00bb_ffi_t *ffi,
                             bool report, core_diagnostics_t *diagnostics);
uint32_t n00bb_mir_generation(n00bb_jit_t *jit);
