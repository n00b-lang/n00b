#include "static_branches.h"
#include "qualified_names.h"

#include "ir/doms.h"
#include "ir/pass.h"
#include "lib/alloc.h"
#include "th/environment.h"

th_type *
n00bb_type_test_source(th_ctx *types, ir_value_t *value)
{
    for (size_t depth = 0; value && depth < 8; depth++) {
        if (th_is_closed(types, value->type)) return value->type;
        ir_instr_t *narrow = value->kind == IR_VAL_INSTR ? value->def
                                                         : nullptr;
        if (!narrow || narrow->op != IR_OP_TYPE_NARROW
            || narrow->n_operands != 2
            || narrow->operands[0].kind != IR_OPD_VALUE
            || narrow->operands[1].kind != IR_OPD_TYPE)
            break;
        ir_value_t *source = narrow->operands[0].value;
        th_type *concrete = source ? source->type : nullptr;
        if (concrete && th_is_closed(types, concrete)
            && !th_env_type_pattern_accepts(types,
                narrow->operands[1].type, concrete)) break;
        value = source;
    }
    return value ? value->type : nullptr;
}

int
n00bb_static_type_match(th_ctx *types, th_type *source, th_type *pattern,
                        bool (*index)(void *context, th_type *type,
                                      uint32_t *out),
                        void *context)
{
    core_string_t trait = {0};
    if (th_kind_of(th_resolve(pattern)) == TH_TRAIT
        && th_trait_name(th_resolve(pattern), &trait))
        return th_env_implements(types, source, trait);
    if (!th_is_closed(types, pattern))
        return th_env_type_pattern_accepts(types, pattern, source);
    uint32_t source_index = 0, pattern_index = 0;
    if (!index(context, source, &source_index)
        || !index(context, pattern, &pattern_index)) return -1;
    return source_index == pattern_index;
}

int
n00bb_static_type_test(const ir_instr_t *test)
{
    if (!test || test->op != IR_OP_TYPE_TEST || test->n_operands != 2
        || test->operands[0].kind != IR_OPD_VALUE
        || test->operands[1].kind != IR_OPD_TYPE
        || !test->operands[0].value || !test->block) return -1;
    th_ctx *types = ir_module_types(test->block->owner->owner);
    th_type *source = n00bb_type_test_source(types, test->operands[0].value);
    th_type *pattern = test->operands[1].type;
    th_type *resolved = source ? th_resolve(source) : nullptr;
    if (!resolved || !pattern || !th_is_closed(types, resolved)
        || th_kind_of(resolved) == TH_SUM || th_kind_of(resolved) == TH_TRAIT
        || th_builtin_kind_of(resolved) == TH_BUILTIN_ANY) return -1;
    core_string_t trait = {0};
    if (th_kind_of(th_resolve(pattern)) == TH_TRAIT
        && th_trait_name(th_resolve(pattern), &trait))
        return th_env_implements(types, resolved, trait);
    if (!th_is_closed(types, pattern))
        return th_env_type_pattern_accepts(types, pattern, resolved);
    return th_hash(types, resolved) == th_hash(types, th_resolve(pattern));
}

static bool *
reachable_blocks(ir_func_t *function)
{
    uint32_t count = function->n_blocks;
    ir_block_t *entry = ir_block_entry(function);
    if (!count || !entry) return nullptr;
    bool *seen = core_alloc_array(bool, count);
    ir_block_t **stack = core_alloc_array(ir_block_t *, count);
    size_t depth = 0;
    seen[entry->index] = true;
    stack[depth++] = entry;
    while (depth) {
        ir_instr_t *term = ir_block_terminator(stack[--depth]);
        for (uint32_t s = 0; term && s < ir_succ_count(term); s++) {
            ir_block_t *next = ir_succ_at(term, s);
            if (!next || seen[next->index]) continue;
            seen[next->index] = true;
            stack[depth++] = next;
        }
    }
    core_free(stack);
    return seen;
}

void
n00bb_drop_unreachable_blocks(ir_func_t *function)
{
    uint32_t count = function->n_blocks;
    bool *seen = reachable_blocks(function);
    if (!seen) return;
    for (uint32_t b = 0; b < count; b++) {
        ir_block_t *block = function->blocks[b];
        for (uint32_t i = 0; seen[b] && i < block->n_instrs; i++) {
            ir_instr_t *in = block->instrs[i];
            if (in->op != IR_OP_PHI) continue;
            uint32_t kept = 0;
            for (uint32_t o = 0; o < in->n_operands; o++) {
                ir_operand_t *arm = &in->operands[o];
                if (arm->kind == IR_OPD_PHI_ARM && arm->phi.block
                    && !seen[arm->phi.block->index]) continue;
                in->operands[kept++] = *arm;
            }
            if (kept != in->n_operands) {
                in->n_operands = kept;
                ir_instr_uses_changed(in);
            }
        }
    }
    for (uint32_t b = count; b-- > 0;) {
        ir_block_t *block = function->blocks[b];
        if (seen[b]) continue;
        while (block->n_instrs
               && ir_instr_erase(block->instrs[block->n_instrs - 1])) {}
        (void)ir_block_erase(block);
    }
    core_free(seen);
}

static ir_instr_t *
branch_type_test(ir_block_t *block)
{
    ir_instr_t *term = block ? ir_block_terminator(block) : nullptr;
    ir_value_t *condition = term && term->op == IR_OP_BRANCH
            && term->n_operands == 3
            && term->operands[0].kind == IR_OPD_VALUE
        ? term->operands[0].value : nullptr;
    ir_instr_t *test = condition && condition->kind == IR_VAL_INSTR
        ? condition->def : nullptr;
    return test && test->op == IR_OP_TYPE_TEST ? test : nullptr;
}

void
n00bb_fold_exit_verdicts(ir_func_t *function)
{
    for (uint32_t b = 0; function && b < function->n_blocks; b++) {
        ir_instr_t *term = ir_block_terminator(function->blocks[b]);
        ir_instr_t *test = branch_type_test(function->blocks[b]);
        if (!test || !ir_annot_get(&test->annots,
                CORE_STRING_STATIC(N00BB_EXIT_VERDICT_KEY)))
            continue;
        int decided = n00bb_static_type_test(test);
        ir_block_t *next = decided >= 0
            ? ir_succ_at(term, decided ? 0 : 1) : nullptr;
        if (!next) continue;
        term->op = IR_OP_JUMP;
        term->n_operands = 0;
        (void)ir_instr_operand_block(term, next);
    }
}

bool
n00bb_fold_static_branches(ir_func_t *function,
                           core_list_t(uint32_t) *outcomes)
{
    bool folded = false;
    uint32_t count = function->n_blocks;
    *outcomes = core_list_new(uint32_t);
    for (uint32_t b = 0; b < count; b++) {
        ir_instr_t *term = ir_block_terminator(function->blocks[b]);
        ir_instr_t *test = branch_type_test(function->blocks[b]);
        int decided = test ? n00bb_static_type_test(test) : -1;
        core_list_push(*outcomes,
                       !test ? 0u : decided < 0 ? 3u : decided ? 2u : 1u);
        ir_block_t *next = decided >= 0
            ? ir_succ_at(term, decided ? 0 : 1) : nullptr;
        if (!next) continue;
        term->op = IR_OP_JUMP;
        term->n_operands = 0;
        folded = ir_instr_operand_block(term, next) || folded;
    }
    bool *reached = reachable_blocks(function);
    for (uint32_t b = 0; b < count; b++)
        if (!reached || !reached[b]) outcomes->data[b] = 0;
    core_free(reached);
    if (folded) n00bb_drop_unreachable_blocks(function);
    th_ctx *types = ir_module_types(function->owner);
    core_dict_t replacements;
    core_dict_init(&replacements, nullptr, nullptr);
    bool replaced = false;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *narrow = function->blocks[b]->instrs[i];
            ir_value_t *source = narrow->op == IR_OP_TYPE_NARROW
                    && narrow->dest && narrow->n_operands == 2
                    && narrow->operands[0].kind == IR_OPD_VALUE
                ? ir_value_replacement(&replacements,
                                       narrow->operands[0].value)
                : nullptr;
            if (!source || !th_is_closed(types, source->type)
                || th_is_closed(types, narrow->dest->type)) continue;
            core_dict_put(&replacements, narrow->dest, source);
            replaced = true;
        }
    if (replaced) ir_func_replace_values(function, &replacements);
    core_dict_free(&replacements);
    return folded || replaced;
}

th_type *
n00bb_trait_contract_named(th_ctx *types, core_string_t name)
{
    const th_env *environment = th_ctx_environment(types);
    th_type *leaf_match = nullptr;
    for (size_t i = 0; environment && name.data
         && i < th_env_declaration_count(environment); i++) {
        th_env_declaration_view_t declaration;
        if (!th_env_declaration_at(environment, i, &declaration)) break;
        if (declaration.kind != TH_ENV_DECLARATION_TRAIT
            || !declaration.qualified_name.data || !declaration.contract)
            continue;
        if (core_string_eq(declaration.qualified_name, name))
            return declaration.contract;
        if (core_string_eq(n00bb_name_leaf(declaration.qualified_name), name))
            leaf_match = leaf_match ? th_poison(types)
                                    : declaration.contract;
    }
    return leaf_match && th_kind_of(leaf_match) == TH_TRAIT
        ? leaf_match : nullptr;
}

size_t
n00bb_trait_method_ordinal(th_type *contract, core_string_t method)
{
    size_t count = contract ? th_trait_len(contract) : 0;
    for (size_t i = 0; i < count; i++) {
        const th_member *member = th_trait_method(contract, i);
        if (member && member->name.data
            && core_string_eq(member->name, method)) return i;
    }
    return count;
}
