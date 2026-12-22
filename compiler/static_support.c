#include "static_support.h"

#include "abi_type_index.h"
#include "compiler_link.h"
#include "compiler_lower.h"
#include "compiler_lower_emit.h"
#include "cached_body.h"
#include "qualified_names.h"
#include "ir/operands.h"

static void index_unit_types(core_dict_t *types, ir_module_t *module)
{
    n00bb_abi_type_index_t *index = n00bb_abi_type_index_new(module);
    if (index && n00bb_abi_type_index_collect_module_types(index, module))
        for (size_t row = 1; row < n00bb_abi_type_index_count(index); row++) {
            th_type *type = n00bb_abi_type_index_at(index, (uint32_t)row);
            uint64_t hash = type ? th_hash(ir_module_types(module), type) : 0;
            if (hash) core_dict_put(types, (void *)(uintptr_t)hash, type);
        }
    n00bb_abi_type_index_free(index);
}

void n00bb_static_drop_declarations(n00bb_link_analysis_t *analysis)
{
    for (size_t u = 0; analysis && u < analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(analysis->units.data[u]);
        ir_func_t *initializer = state && state->ir_module
            ? ir_func_find(state->ir_module,
                CORE_STRING_STATIC(N00BB_MODULE_INIT_NAME)) : nullptr;
        for (uint32_t b = 0; initializer && b < initializer->n_blocks; b++) {
            ir_block_t *block = initializer->blocks[b];
            for (uint32_t i = 0; i < block->n_instrs;) {
                ir_instr_t *in = block->instrs[i];
                if (in->n_operands == 2
                    && ir_annot_get(&in->annots, N00BB_DECLARATION_KEY)
                    && ir_instr_erase(in)) i = 0;
                else i++;
            }
        }
    }
}

th_type *n00bb_known_type_for_hash(n00bb_link_analysis_t *analysis,
                                   uint64_t typehash)
{
    if (!analysis->known_types_ready) {
        core_dict_init(&analysis->known_types, nullptr, nullptr);
        analysis->known_types_ready = true;
        for (size_t i = 0; i < analysis->units.len; i++) {
            ir_module_t *module = tu_state(analysis->units.data[i])->ir_module;
            if (module) index_unit_types(&analysis->known_types, module);
        }
    }
    return core_dict_get(&analysis->known_types,
        (void *)(uintptr_t)typehash, nullptr);
}

ir_func_t *
n00bb_static_function_body(ir_func_t *function)
{
    return n00bb_cached_body(function);
}

ir_func_t *
n00bb_trait_method_function(n00bb_link_analysis_t *analysis,
                            const th_env_method_t *chosen)
{
    th_ctx *types = analysis ? ir_ctx_types(analysis->ir_context) : nullptr;
    if (!types || !chosen || !chosen->contract) return nullptr;
    uint64_t wanted = th_hash(types,
                              th_func_collect_rest(types, chosen->contract));
    core_string_t root = n00bb_function_root(
        n00bb_name_leaf(chosen->qualified_name));
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        n00bb_tu_state_t *state = tu_state(unit);
        ir_module_t *module = state ? state->ir_module : nullptr;
        if (!module || (!core_string_eq(ir_module_name(module), chosen->module)
                && !core_string_eq(unit->module.identifier, chosen->module)))
            continue;
        for (size_t f = 0; f < ir_func_count(module); f++) {
            ir_func_t *function = ir_func_at(module, f);
            if (n00bb_names_function(root, function->name)
                && th_hash(ir_module_types(module), function->type) == wanted)
                return function;
        }
    }
    return nullptr;
}

ir_func_t *
n00bb_static_trait_method(n00bb_link_analysis_t *analysis, th_type *receiver,
                          core_string_t trait, core_string_t method)
{
    th_ctx *types = analysis ? ir_ctx_types(analysis->ir_context) : nullptr;
    th_env_method_t chosen = {0};
    th_env_method_status_t status = types && receiver && trait.data
        ? th_env_method_resolve(types, receiver, trait, method, &chosen)
        : TH_ENV_METHOD_NOT_FOUND;
    if (status != TH_ENV_METHOD_FOUND && types && receiver) {
        th_type *definition = th_type_definition(types, receiver);
        if (definition && th_resolve(definition) != th_resolve(receiver))
            status = th_env_method_resolve(types, definition, trait, method,
                                           &chosen);
    }
    if (status != TH_ENV_METHOD_FOUND && types && receiver)
        status = th_env_method_resolve_by_name(types, receiver, method,
                                               &chosen, nullptr);
    if (status != TH_ENV_METHOD_FOUND) return nullptr;
    return n00bb_static_function_body(
        n00bb_trait_method_function(analysis, &chosen));
}
