#include "comptime_output.h"
#include "compiler_lower.h"
#include "ir/pdg.h"
#include "ir/operands.h"
#include "lib/alloc.h"

static int
runtime_boolean(ir_value_t *value, const bool *runtime, unsigned depth)
{
    ir_instr_t *in = value && depth < 32 ? value->def : nullptr;
    if (!in) return -1;
    if (ir_pdg_reads_comptime(in)
        && !ir_annot_get(&in->annots, CORE_STRING_STATIC(N00BB_COMPTIME_TRANSITION_KEY))) return 0;
    if (in->op == IR_OP_CONST && in->n_operands == 1
        && in->operands[0].kind == IR_OPD_CONST && !in->operands[0].lit.is_float
        && !in->operands[0].lit.text.data && !in->operands[0].lit.i.neg
        && in->operands[0].lit.i.mag <= 1) return (int)in->operands[0].lit.i.mag;
    if (in->op == IR_OP_PHI) {
        int result = -1;
        for (uint32_t p = 0; p < in->n_operands; p++) {
            const ir_operand_t *arm = &in->operands[p];
            if (arm->kind != IR_OPD_PHI_ARM || !runtime[arm->phi.block->index]) continue;
            int value = runtime_boolean(arm->phi.value, runtime, depth + 1);
            if (value < 0 || (result >= 0 && result != value)) return -1;
            result = value;
        }
        return result;
    }
    int left = in->n_operands ? runtime_boolean(ir_operand_value(&in->operands[0]), runtime, depth + 1) : -1;
    if (in->op == IR_OP_COPY || in->op == IR_OP_TYPE_NARROW) return left;
    if (in->op == IR_OP_NOT) return left < 0 ? -1 : !left;
    int right = in->n_operands > 1 ? runtime_boolean(ir_operand_value(&in->operands[1]), runtime, depth + 1) : -1;
    if (in->op == IR_OP_AND && (left == 0 || right == 0)) return 0;
    if (in->op == IR_OP_OR && (left == 1 || right == 1)) return 1;
    if (left < 0 || right < 0) return -1;
    if (in->op == IR_OP_EQ) return left == right;
    if (in->op == IR_OP_NE || in->op == IR_OP_XOR) return left != right;
    if (in->op == IR_OP_AND) return left && right;
    if (in->op == IR_OP_OR) return left || right;
    return -1;
}

bool *
n00bb_explicit_comptime_blocks(ir_func_t *function)
{
    if (!function || !function->n_blocks) return nullptr;
    bool *runtime = core_alloc_array(bool, function->n_blocks);
    bool entry_intent = n00bb_const_initializer(function)
        || core_string_eq(function->name, CORE_STRING_STATIC(N00BB_COMPTIME_START_NAME));
    bool phase = entry_intent;
    for (uint32_t b = 0; !phase && b < function->n_blocks; b++)
        for (uint32_t i = 0; !phase && i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *in = function->blocks[b]->instrs[i];
            phase = ir_pdg_reads_comptime(in)
                && !ir_annot_get(&in->annots, CORE_STRING_STATIC(N00BB_COMPTIME_TRANSITION_KEY));
        }
    if (!phase) return runtime;
    runtime[ir_block_entry(function)->index] = true;
    bool changed;
    do {
        changed = false;
        for (uint32_t b = 0; b < function->n_blocks; b++) {
            if (!runtime[b]) continue;
            ir_instr_t *term = ir_block_terminator(function->blocks[b]);
            int condition = term && term->op == IR_OP_BRANCH && term->n_operands == 3
                ? runtime_boolean(ir_operand_value(&term->operands[0]), runtime, 0) : -1;
            for (uint32_t s = 0; term && s < ir_succ_count(term); s++) {
                if (condition >= 0 && s != (condition ? 0u : 1u)) continue;
                ir_block_t *next = ir_succ_at(term, s);
                if (!next || runtime[next->index]) continue;
                runtime[next->index] = true;
                changed = true;
            }
        }
    } while (changed);
    for (uint32_t b = 0; b < function->n_blocks; b++) runtime[b] = entry_intent || !runtime[b];
    return runtime;
}

