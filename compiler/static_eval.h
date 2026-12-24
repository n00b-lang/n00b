#pragma once

#include "compiler_link.h"

bool n00bb_static_evaluate(n00bb_link_analysis_t *analysis,
    core_list_t(core_translation_unit_ptr_t) *units,
    core_diagnostics_t *diagnostics);
