#include "ir/ir.h"
#include "ir/operands.h"
#include "ir/pass.h"
#include "harness.h"

#define S(x) CORE_STRING_STATIC(x)

int main(void)
{
    ir_ctx_t *ctx = ir_ctx_new();
    ir_module_t *module = ir_module_new(ctx, S("m"), &ir_profile_bce, S("test"));
    th_type *type = ir_profile_scalar(module, IR_CLASS_UINT, 64);
    th_type *signature = th_func_with_error(ir_ctx_types(ctx), type, nullptr,
                                            nullptr, 0, nullptr, nullptr, 0);
    ir_func_t *function = ir_func_add(module, S("f"), signature, IR_LINK_INTERNAL);
    ir_value_t *value = ir_param_add(function, S("value"), type);
    ir_value_t *replacement = ir_param_add(function, S("replacement"), type);
    ir_block_t *block = ir_block_add(function, S("entry"));

    check("a parameter without users is unused", !ir_value_has_uses(function, value));
    for (unsigned kind = 0; kind < 4; kind++) {
        ir_instr_t *user = ir_instr_add(block, kind == 3 ? IR_OP_PHI : IR_OP_DISPATCH);
        if (kind != 3) ir_instr_operand_name(user, S("callee"));
        bool added = kind == 0 ? ir_instr_operand_value(user, value)
                   : kind == 1 ? ir_instr_operand_named(user, S("argument"), value)
                   : kind == 2 ? ir_instr_operand_fresh(user, value)
                               : ir_instr_operand_phi_arm(user, block, value);
        check("the operand was added", added);
        check("every value-bearing operand keeps its producer alive",
              ir_value_has_uses(function, value));
        ir_value_replace_uses(function, value, replacement, nullptr, nullptr);
        check("replacement removes the original use", !ir_value_has_uses(function, value));
        check("replacement records the new use", ir_value_has_uses(function, replacement));
        check("the user was erased", ir_instr_erase(user));
        check("erased users do not keep a value alive", !ir_value_has_uses(function, replacement));
    }
    th_ctx *types = ir_ctx_types(ctx);
    th_type *element = th_var(types);
    th_arg argument = {.kind = TH_ARG_TYPE, .type = element};
    th_type *state = th_apply(types, S("m.State"), &argument, 1);
    th_member field = {.name = S("value"), .type = element};
    check("the source record definition is registered", ir_type_define(module, state, th_record(types, &field, 1)));
    th_type *reference = th_ind(types, 0, state);
    th_param parameter = {.type = reference, .mode = TH_IN};
    th_type *read_type = th_func_with_error(types, th_nil(types), nullptr, &parameter, 1, nullptr, nullptr, 0);
    ir_func_t *reader = ir_func_add(module, S("read"), read_type, IR_LINK_INTERNAL);
    ir_value_t *input = ir_param_add(reader, S("state"), reference);
    ir_block_t *entry = ir_block_add(reader, S("entry"));
    ir_instr_t *projection = ir_instr_add(entry, IR_OP_FIELD);
    check("the source projection is built", ir_instr_set_dest(projection, S("slot"), th_ind(types, 0, element))
        && ir_instr_operand_value(projection, input) && ir_instr_operand_name(projection, S("value")));
    ir_instr_add(entry, IR_OP_RETURN);
    th_member metadata_fields[] = {
        {.name = S("subject"), .type = element},
        {.name = S("marker"), .type = th_name(types, S("m.Semantic_Marker"))},
    };
    check("semantic type metadata is attached", ir_annot_set(ctx, &reader->annots,
        (ir_annot_t){.key = S("test.metadata"), .kind = IR_ANNOT_TYPE,
            .t = th_record(types, metadata_fields, 2)}));
    for (unsigned changed = 0; changed < 2; changed++) {
        ir_module_t *destination = ir_module_new(ctx, changed ? S("partial") : S("same"), &ir_profile_bce, S("test"));
        th_type *replacement_type = th_var(types);
        const th_type *from[] = {element};
        th_type *to[] = {replacement_type};
        core_string_t failure = {0};
        ir_func_t *copy = ir_func_clone_into(reader, destination, S("read"), from, to, changed, &failure);
        check("a function using a pointer to a named record is cloned", copy != nullptr);
        if (!copy) continue;
        th_type *record = th_ind_referent(copy->params[0]->type);
        th_type *definition = ir_type_definition(destination, record);
        check("the pointee definition survives unchanged and partial clones", definition != nullptr);
        const th_arg *bound = th_named_arg(record, 0);
        check("the field type follows the cloned parameter type", definition && bound
            && th_record_lookup(definition, S("value")) == bound->type);
        if (changed) check("the requested substitution is retained", bound && bound->type == replacement_type);
        check("cloning preserves operand use accounting", ir_func_uses_consistent(copy));
        ir_annot_t *metadata = ir_annot_get(&copy->annots, S("test.metadata"));
        check("semantic metadata follows the same type substitution", metadata && metadata->kind == IR_ANNOT_TYPE
            && th_record_lookup(metadata->t, S("subject")) == bound->type);
        bool executable = false;
        for (size_t t = 0; metadata && t < ir_type_count(destination); t++)
            executable |= th_same_type(ir_type_at(destination, t), metadata->t);
        check("metadata alone does not create an executable ABI type", metadata && !executable);
    }
    ir_func_t *owned = ir_func_add(module, S("owned"), signature, IR_LINK_INTERNAL);
    ir_block_t *owned_entry = ir_block_add(owned, S("entry"));
    th_type *pointer = th_ind(ir_ctx_types(ctx), 0, type);
    ir_instr_t *allocation = ir_instr_add(owned_entry, IR_OP_ALLOC);
    check("an owning local has storage", ir_instr_set_dest(allocation, S("storage"), pointer)
        && ir_instr_operand_type(allocation, type));
    ir_instr_t *load = ir_instr_add(owned_entry, IR_OP_LOAD);
    check("the owning value is loaded", ir_instr_set_dest(load, S("loaded"), type)
        && ir_instr_operand_value(load, allocation->dest));
    ir_instr_t *consume = ir_instr_add(owned_entry, IR_OP_CONSUME);
    check("ownership transfer retains its storage marker", ir_instr_set_dest(consume, S("moved"), type)
        && ir_instr_operand_value(consume, load->dest) && ir_instr_operand_value(consume, allocation->dest));
    check("an ownership marker does not make local storage escape", ir_allocation_has_only_local_uses(owned, allocation));
    th_param escaped = {.type = pointer};
    th_type *escape_signature = th_func_with_error(ir_ctx_types(ctx), type, nullptr, &escaped, 1, nullptr, nullptr, 0);
    ir_func_t *escape = ir_func_add(module, S("escape"), escape_signature, IR_LINK_EXTERNAL);
    ir_param_add(escape, S("address"), pointer);
    ir_instr_t *call = ir_instr_add(owned_entry, IR_OP_CALL);
    check("the same address can have a real escaping use", ir_instr_set_dest(call, S("escaped"), type)
        && ir_instr_operand_value(call, ir_func_address(module, escape))
        && ir_instr_operand_value(call, allocation->dest) && ir_instr_set_call_signature(call, escape_signature));
    check("ignoring ownership metadata does not hide an escaping use", !ir_allocation_has_only_local_uses(owned, allocation));
    ir_ctx_free(ctx);
    return report("ir uses");
}
