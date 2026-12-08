#include "lower_internal.h"
#include "compiler_wrap.h"
#include "compiler_types.h"
#include "compiler_rewrite.h"
#include "parse/rewrite.h"
#include "ir/doms.h"
#include "ir/pass.h"

#define HANDLER_ARGUMENT N00BB_WRAP_HANDLER_ARGUMENT_KEY
#define HANDLER_FIELD N00BB_WRAP_HANDLER_FIELD_KEY
#define HANDLER_CONFIG CORE_STRING_STATIC("n00bb.handler-config")
#define HANDLER_NEXT CORE_STRING_STATIC("n00bb.handler-next")
#define HANDLER_WOVEN CORE_STRING_STATIC("n00bb.handler-woven")

typedef struct {
    core_string_t name;
    th_type *type;
    th_mode mode;
    int32_t argument;
    bool field;
    bool config;
    bool next;
    bool self;
    bool context;
    bool capture;
} handler_parameter_t;
core_list_decl(handler_parameter_t);
core_list_decl(th_member);




static bool
handler_set_identifier(parse_tree_t *parent, core_string_t old, core_string_t name)
{
    for (size_t i = 0; parent && i < core_tree_num_children(parent); i++) {
        parse_tree_t *child = core_tree_child(parent, i);
        if (!core_tree_is_leaf(child) || !core_string_eq(parse_tree_leaf_text(child), old)) continue;
        parse_tree_t *replacement = parse_tree_make_synthetic_token(PARSE_TOK_IDENTIFIER, name);
        if (!replacement) return false;
        parse_token_copy_location(parse_node_token(replacement), parse_node_token(child));
        if (!core_tree_set_child(parent, i, replacement)) return false;
        parse_tree_free(child);
        return true;
    }
    return false;
}

static void
handler_copy_location(parse_tree_t *node, const parse_token_info_t *location)
{
    if (!node) return;
    if (core_tree_is_leaf(node)) {
        if (parse_node_token(node) && location) parse_token_copy_location(parse_node_token(node), location);
        return;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++) handler_copy_location(core_tree_child(node, i), location);
}

static core_string_t
handler_identifier(parse_tree_t *node)
{
    while (node && !core_tree_is_leaf(node) && core_tree_num_children(node) == 1)
        node = core_tree_child(node, 0);
    return node && core_tree_is_leaf(node) ? parse_tree_leaf_text(node) : (core_string_t){0};
}

static parse_tree_t *
handler_call_syntax(parse_grammar_t *grammar, size_t count, bool failure,
                     const parse_token_info_t *location)
{
    core_buffer_t text = {0};
    core_buffer_printf(&text, "func pending() { return wrapDefault(");
    for (size_t i = 0; i < count; i++) core_buffer_printf(&text, "%sarg%zu", i ? ", " : "", i);
    core_buffer_printf(&text, ")%s }", failure ? "!" : "");
    parse_tree_t *root = n00bb_wrap_parse_tree(grammar, core_buffer_string(&text));
    core_buffer_release(&text);
    parse_tree_t *returned = n00bb_find_node(grammar, root, CORE_STRING_STATIC("return-stmt"));
    parse_tree_t *expression = child_nt(grammar, returned, CORE_STRING_STATIC("expression"));
    parse_tree_t *call = n00bb_find_node(grammar, expression, CORE_STRING_STATIC("postfix-expr"));
    parse_tree_t *copy = call ? parse_tree_clone(call) : nullptr;
    parse_tree_free(root);
    handler_copy_location(copy, location);
    return copy;
}

static bool
handler_replace_names(parse_tree_t *node, size_t count, const handler_parameter_t *parameters)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (!handler_set_identifier(node, CORE_STRING_STATIC("wrapDefault"), CORE_STRING_STATIC("$wrap_next_default"))) {
        for (size_t i = 0; i < count; i++) {
            core_buffer_t old = {0};
            core_buffer_printf(&old, "arg%zu", i);
            bool replaced = handler_set_identifier(node, core_buffer_string(&old), parameters[i].name);
            core_buffer_release(&old);
            if (replaced) break;
        }
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!handler_replace_names(core_tree_child(node, i), count, parameters)) return false;
    return true;
}

static parse_tree_t *
handler_next_result(parse_grammar_t *grammar, parse_tree_t *statement)
{
    parse_tree_t *expression = child_nt(grammar, statement, CORE_STRING_STATIC("expression"));
    parse_tree_t *call = expression;
    while (call && !core_tree_is_leaf(call) && core_tree_num_children(call) == 1) call = core_tree_child(call, 0);
    if (call && core_tree_num_children(call) == 2 && parse_tree_leaf_is(core_tree_child(call, 1), CORE_STRING_STATIC("!"))) {
        call = core_tree_child(call, 0);
        while (!core_tree_is_leaf(call) && core_tree_num_children(call) == 1) call = core_tree_child(call, 0);
    }
    if (!call || !nt_is(grammar, call, CORE_STRING_STATIC("postfix-expr"))
        || !core_string_eq(handler_identifier(core_tree_child(call, 0)), CORE_STRING_STATIC("next"))) return nullptr;
    parse_tree_t *root = n00bb_wrap_parse_tree(grammar,
        CORE_STRING_STATIC("func pending() { result = placeholder }"));
    parse_tree_t *assignment = n00bb_find_node(grammar, root, CORE_STRING_STATIC("assign-stmt"));
    parse_tree_t *copy = assignment ? parse_tree_clone(assignment) : nullptr;
    parse_tree_free(root);
    parse_tree_t *old = child_nt(grammar, copy, CORE_STRING_STATIC("expression"));
    for (size_t i = 0; old && i < core_tree_num_children(copy); i++)
        if (core_tree_child(copy, i) == old) {
            parse_tree_t *value = parse_tree_clone(expression);
            if (!value || !core_tree_set_child(copy, i, value)) { parse_tree_free(copy); return nullptr; }
            parse_tree_free(old);
            handler_copy_location(copy, parse_tree_find_first_terminal(statement));
            return copy;
        }
    parse_tree_free(copy);
    return nullptr;
}

static bool
handler_rebinds(parse_grammar_t *grammar, parse_tree_t *node, core_string_t name)
{
    if (!node || core_tree_is_leaf(node)) return false;
    if ((nt_is(grammar, node, CORE_STRING_STATIC("assign-stmt"))
            || nt_is(grammar, node, CORE_STRING_STATIC("binop-assign-stmt")))
        && core_string_eq(handler_identifier(core_tree_child(node, 0)), name)) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (handler_rebinds(grammar, core_tree_child(node, i), name)) return true;
    return false;
}

static bool
handler_expand_next(parse_grammar_t *grammar, parse_tree_t *node, size_t count, bool failure, bool result, const handler_parameter_t *parameters)
{
    if (!node || core_tree_is_leaf(node)) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *child = core_tree_child(node, i);
        if (result && (nt_is(grammar, child, CORE_STRING_STATIC("expression-stmt"))
                || (nt_is(grammar, node, CORE_STRING_STATIC("body-stmts"))
                    && nt_is(grammar, child, CORE_STRING_STATIC("value-stmt"))))) {
            parse_tree_t *replacement = handler_next_result(grammar, child);
            if (replacement) {
                if (!core_tree_set_child(node, i, replacement)) return false;
                parse_tree_free(child);
                child = replacement;
            }
        }
        if (nt_is(grammar, child, CORE_STRING_STATIC("postfix-expr"))
            && core_tree_num_children(child) == 3
            && parse_tree_leaf_is(core_tree_child(child, 1), CORE_STRING_STATIC("("))
            && parse_tree_leaf_is(core_tree_child(child, 2), CORE_STRING_STATIC(")"))
            && core_string_eq(handler_identifier(core_tree_child(child, 0)), CORE_STRING_STATIC("next"))) {
            bool propagated = core_tree_num_children(node) == 2
                && parse_tree_leaf_is(core_tree_child(node, 1), CORE_STRING_STATIC("!"));
            parse_tree_t *replacement = handler_call_syntax(grammar, count, failure && !propagated,
                parse_tree_find_first_terminal(child));
            if (!replacement || !handler_replace_names(replacement, count, parameters)
                || !core_tree_set_child(node, i, replacement)) return false;
            parse_tree_free(child);
        } else if (!handler_expand_next(grammar, child, count, failure, result, parameters)) return false;
    }
    return true;
}

static bool
handler_descriptor_reference(parse_tree_t *node, core_string_t name, parse_sym_entry_t *descriptor)
{
    if (!core_string_eq(handler_identifier(node), name)) return false;
    while (node) {
        parse_sym_entry_t *symbol = parse_tree_sym(node);
        if (symbol) return canonical_symbol(symbol) == canonical_symbol(descriptor);
        if (core_tree_is_leaf(node) || core_tree_num_children(node) != 1) break;
        node = core_tree_child(node, 0);
    }
    return false;
}

static bool
handler_descriptor_args(parse_tree_t *node, core_string_t name, parse_sym_entry_t *descriptor)
{
    return node && core_tree_num_children(node) == 3
        && parse_tree_leaf_is(core_tree_child(node, 1), CORE_STRING_STATIC("."))
        && handler_descriptor_reference(core_tree_child(node, 0), name, descriptor)
        && parse_tree_leaf_is(core_tree_child(node, 2), CORE_STRING_STATIC("args"));
}

static bool
handler_bind_argument_reference(parse_tree_t *node, parse_sym_entry_t *parameter)
{
    if (!node) return false;
    if (core_tree_is_leaf(node)) return true;
    if (!parse_tree_set_resolution_symbol(node, parameter)
        || !parse_tree_set_type(node, parameter->type)) return false;
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!handler_bind_argument_reference(core_tree_child(node, i), parameter)) return false;
    return true;
}

static parse_tree_t *
handler_argument_syntax(parse_grammar_t *grammar, size_t argument, bool place,
                         const parse_token_info_t *location)
{
    core_buffer_t source = {0};
    if (place) core_buffer_printf(&source, "func pending() { arg%zu += 0 }", argument);
    else core_buffer_printf(&source, "func pending() { return arg%zu }", argument);
    parse_tree_t *root = n00bb_wrap_parse_tree(grammar, core_buffer_string(&source));
    core_buffer_release(&source);
    parse_tree_t *syntax = place ? n00bb_find_node(grammar, root, CORE_STRING_STATIC("place"))
        : n00bb_find_node(grammar, child_nt(grammar, n00bb_find_node(grammar, root,
            CORE_STRING_STATIC("return-stmt")), CORE_STRING_STATIC("expression")), CORE_STRING_STATIC("postfix-expr"));
    parse_tree_t *copy = syntax ? parse_tree_clone(syntax) : nullptr;
    parse_tree_free(root);
    handler_copy_location(copy, location);
    return copy;
}

static bool
handler_metadata_types(parse_grammar_t *grammar, n00bb_tu_state_t *state,
                         parse_tree_t *node, th_type *type, th_type *signature)
{
    if (!node || !type) return false;
    if (core_tree_is_leaf(node)) return true;
    if (!parse_tree_set_type(node, type)) return false;
    if (nt_is(grammar, node, CORE_STRING_STATIC("named-field"))) {
        th_type *field = th_record_lookup(type, first_token_text(node));
        return field && parse_tree_set_type(node, field)
            && handler_metadata_types(grammar, state,
                child_nt(grammar, node, CORE_STRING_STATIC("expression")), field, nullptr);
    }
    if (signature && nt_is(grammar, node, CORE_STRING_STATIC("primary"))) {
        n00bb_node_facts_t *facts = core_arena_alloc(&state->semantic_values, sizeof(*facts));
        if (!facts) return false;
        facts->type_literal = signature;
        parse_tree_set_frontend_data(node, facts);
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!handler_metadata_types(grammar, state, core_tree_child(node, i), type, signature)) return false;
    return true;
}

static parse_tree_t *
handler_descriptor_metadata(parse_grammar_t *grammar, core_translation_unit_t *definition,
                              core_string_t property, ir_func_t *target, th_type *signature,
                              const parse_token_info_t *location)
{
    n00bb_tu_state_t *state = tu_state(definition);
    th_ctx *types = state->types;
    th_type *text = th_name(types, CORE_STRING_STATIC("string"));
    th_type *number = th_name(types, CORE_STRING_STATIC("uint"));
    th_type *type = nullptr;
    th_type *described = nullptr;
    core_buffer_t expression = {0};
    ir_annot_t *call_target = target ? ir_annot_get(&target->annots, N00BB_WRAP_CALL_TARGET_KEY) : nullptr;
    ir_func_t *origin = call_target && call_target->v ? call_target->v->owner : target;
    for (uint32_t depth = 0; origin && depth < 64; depth++) {
        ir_annot_t *inner = ir_annot_get(&origin->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        if (!inner) inner = ir_annot_get(&origin->annots, N00BB_WRAP_CALL_ORIGIN_KEY);
        if (!inner || !inner->v) break;
        origin = n00bb_cached_body(inner->v->owner);
    }
    if (!origin) return nullptr;
    ir_annot_t *storage = target ? ir_annot_get(&target->annots, N00BB_WRAP_STORAGE_KIND_KEY) : nullptr;
    bool intrinsic = storage && (storage->i.mag == N00BB_STORAGE_ALLOCATE || storage->i.mag == N00BB_STORAGE_RELEASE);
    core_string_t symbol_module = intrinsic ? CORE_STRING_STATIC("storage") : ir_module_name(origin->owner);
    core_string_t symbol_name = intrinsic ? n00bb_storage_target_name((n00bb_storage_target_t)storage->i.mag) : n00bb_function_root(origin->name);
    if (core_string_eq(property, CORE_STRING_STATIC("signature"))) {
        type = th_name(types, CORE_STRING_STATIC("typespec"));
        described = signature;
        core_buffer_puts(&expression, "wrapperSignature");
    } else if (core_string_eq(property, CORE_STRING_STATIC("symbol"))) {
        th_member members[] = {
            {.name = CORE_STRING_STATIC("module"), .type = text},
            {.name = CORE_STRING_STATIC("name"), .type = text},
            {.name = CORE_STRING_STATIC("id"), .type = text},
        };
        type = th_record(types, members, 3);
        core_buffer_puts(&expression, "(module = ");
        core_buffer_append_quoted(&expression, symbol_module);
        core_buffer_puts(&expression, ", name = ");
        core_buffer_append_quoted(&expression, symbol_name);
        core_buffer_puts(&expression, ", id = ");
        core_buffer_t id = {0};
        core_buffer_append_string(&id, symbol_module);
        core_buffer_putc(&id, ':');
        core_buffer_append_string(&id, storage ? symbol_name : origin->name);
        if (storage) core_buffer_printf(&id, ":%llu", (unsigned long long)th_hash(types, signature));
        core_buffer_append_quoted(&expression, core_buffer_string(&id));
        core_buffer_release(&id);
        core_buffer_putc(&expression, ')');
    } else if (core_string_eq(property, CORE_STRING_STATIC("site"))) {
        th_member members[] = {
            {.name = CORE_STRING_STATIC("file"), .type = text},
            {.name = CORE_STRING_STATIC("line"), .type = number},
            {.name = CORE_STRING_STATIC("column"), .type = number},
        };
        type = th_record(types, members, 3);
        ir_func_t *site = call_target ? target : origin;
        core_string_t file = ir_file_path(site->owner, site->span.file);
        bool known = file.u8_bytes && ir_span_known(site->span);
        core_buffer_puts(&expression, "(file = ");
        core_buffer_append_quoted(&expression, known ? file : (core_string_t){0});
        core_buffer_printf(&expression, ", line = %u, column = %u)",
            known ? site->span.start_line : 0, known ? site->span.start_col : 0);
    }
    if (!type) { core_buffer_release(&expression); return nullptr; }
    core_buffer_t source = {0};
    core_buffer_puts(&source, "func pending() { return ");
    core_buffer_append_string(&source, core_buffer_string(&expression));
    core_buffer_puts(&source, " }");
    core_buffer_release(&expression);
    parse_tree_t *root = n00bb_wrap_parse_tree(grammar, core_buffer_string(&source));
    core_buffer_release(&source);
    parse_tree_t *syntax = n00bb_find_node(grammar, child_nt(grammar, n00bb_find_node(grammar, root,
        CORE_STRING_STATIC("return-stmt")), CORE_STRING_STATIC("expression")), CORE_STRING_STATIC("postfix-expr"));
    parse_tree_t *copy = syntax ? parse_tree_clone(syntax) : nullptr;
    parse_tree_free(root);
    if (copy && !handler_metadata_types(grammar, state, copy, type, described)) {
        parse_tree_free(copy);
        copy = nullptr;
    }
    handler_copy_location(copy, location);
    return copy;
}

static parse_tree_t *
handler_arguments_syntax(parse_grammar_t *grammar, core_translation_unit_t *definition,
                         parse_sym_entry_t *descriptor, size_t first, parse_sym_entry_t *const *parameters,
                         const parse_token_info_t *location)
{
    n00bb_tu_state_t *state = tu_state(definition);
    parse_tree_t *root = n00bb_wrap_parse_tree(grammar,
        CORE_STRING_STATIC("func pending() { return wrapperArguments }"));
    parse_tree_t *syntax = n00bb_find_node(grammar, child_nt(grammar, n00bb_find_node(grammar, root,
        CORE_STRING_STATIC("return-stmt")), CORE_STRING_STATIC("expression")), CORE_STRING_STATIC("postfix-expr"));
    parse_tree_t *copy = syntax ? parse_tree_clone(syntax) : nullptr;
    parse_tree_free(root);
    th_type *type = n00bb_wrapper_arguments_type(state->types, descriptor->type);
    if (!copy || !type || !handler_bind_argument_reference(copy, descriptor)) return nullptr;
    parse_tree_t *primary = n00bb_find_node(grammar, copy, CORE_STRING_STATIC("primary"));
    n00bb_node_facts_t *facts = primary ? core_arena_alloc(&state->semantic_values, sizeof(*facts)) : nullptr;
    if (!facts || !parse_tree_set_type(copy, type) || !parse_tree_set_type(primary, type)) return nullptr;
    facts->wrapper_arguments = descriptor->type;
    facts->wrapper_argument_start = first;
    size_t count = th_func_nparams(th_resolve(descriptor->type));
    facts->wrapper_argument_symbols = core_arena_alloc(&state->semantic_values, count * sizeof(*parameters));
    if (count && !facts->wrapper_argument_symbols) return nullptr;
    for (size_t p = 0; p < count; p++) facts->wrapper_argument_symbols[p] = parameters[p];
    parse_tree_set_frontend_data(primary, facts);
    handler_copy_location(copy, location);
    return copy;
}

ir_lower_result_t
n00bb_lower_wrapper_arguments(ir_lower_context_t *context,
                               const n00bb_node_facts_t *facts, ir_span_t span)
{
    th_ctx *types = ir_module_types(context->module);
    th_type *signature = th_resolve(facts->wrapper_arguments);
    if (facts->wrapper_argument_indexed) {
        size_t index = facts->wrapper_argument_start + facts->wrapper_argument_position;
        ir_local_t *local = facts->wrapper_argument_symbols
            ? ir_lower_bound_local(context, facts->wrapper_argument_symbols[0]) : nullptr;
        ir_value_t *value = local ? n00bb_emit_local_read(context, local, span)
            : index < context->function->n_params ? context->function->params[index] : nullptr;
        return value ? (ir_lower_result_t){IR_LOWER_VALUE, value}
            : lower_internal(context, span, "descriptor argument has no normalized parameter");
    }
    if (!ir_annot_set_bool(ir_module_ctx(context->module), &context->function->annots,
            N00BB_WRAP_ARGUMENTS_FUNCTION_KEY, true))
        return lower_internal(context, span, "could not retain argument-view initialization obligations");
    th_type *type = n00bb_wrapper_arguments_type(types, signature);
    th_type *representation = type ? th_type_definition(types, type) : nullptr;
    if (!representation || !ir_type_define(context->module, type, representation))
        return lower_internal(context, span, "wrapper argument view has no representation");
    core_list_t(n00bb_ir_value_ptr_t) slots = core_list_new(n00bb_ir_value_ptr_t);
    bool ok = true;
    for (size_t p = 0; ok && p < th_func_nparams(signature); p++) {
        size_t index = facts->wrapper_argument_start + p;
        const th_param *parameter = th_func_param(signature, p);
        ir_value_t *value = index < context->function->n_params ? context->function->params[index] : nullptr;
        if (value && !th_mode_by_reference(parameter->mode)) {
            ir_local_t *owner = ir_lower_bound_local(context, facts->wrapper_argument_symbols[p]);
            if (!owner && (parameter->mode == TH_IN || parameter->mode == TH_VIEW)) {
                core_buffer_t name = {0};
                core_buffer_printf(&name, "__wrap_input_%zu_%llu", p, (unsigned long long)context->next_value_id++);
                owner = ir_local_add(context->function, core_buffer_string(&name), parameter->type);
                core_buffer_release(&name);
                if (owner) owner->synthetic = true;
                if (!owner || !n00bb_emit_local_write(context, owner, value, span)) {
                    ok = false;
                    break;
                }
            }
            ir_instr_t *take = ir_lower_emit_instruction(context, IR_OP_ADDRESS_OF, span);
            value = take && ir_lower_set_temp_dest(context, take, CORE_STRING_STATIC("__wrap_slot_"),
                th_ind(types, 0, parameter->type))
                && (owner ? ir_instr_operand_local(take, owner) : ir_instr_operand_value(take, value))
                ? take->dest : nullptr;
        }
        ok = value != nullptr;
        core_list_push(slots, value);
    }
    ir_instr_t *aggregate = ok ? ir_lower_emit_instruction(context, IR_OP_AGGREGATE, span) : nullptr;
    ok = aggregate && ir_lower_set_temp_dest(context, aggregate, CORE_STRING_STATIC("__wrap_arguments_"), type);
    for (size_t p = 0; ok && p < slots.len; p++) ok = ir_instr_operand_value(aggregate, slots.data[p]);
    core_list_free(slots);
    return ok ? (ir_lower_result_t){IR_LOWER_VALUE, aggregate->dest}
        : lower_internal(context, span, "could not create a wrapper argument view");
}

static bool
keep_owned_parameter_initialization(const ir_instr_t *instruction, void *state)
{
    return instruction->block == state;
}

bool
n00bb_initialize_owned_argument_views(ir_func_t *function)
{
    ir_module_t *module = function->owner;
    th_ctx *types = ir_module_types(module);
    th_type *signature = th_resolve(function->type);
    if (!function->n_blocks || !th_is_closed(types, signature)
        || ir_annot_bool(&function->annots, N00BB_WRAP_OWNED_PARAMETERS_KEY)) return true;
    bool needed = false;
    for (size_t p = 0; p < th_func_nparams(signature); p++)
        needed |= th_func_param(signature, p)->mode == TH_CONSUME
            && n00bb_wrapper_arguments_signature(th_func_param(signature, p)->type);
    if (!needed) return true;
    ir_block_t *entry = function->blocks[0];
    ir_block_t *scratch = ir_block_add(function, CORE_STRING_STATIC("__wrap_owned_parameters"));
    ir_lower_context_t context = {.module = module, .function = function, .block = scratch, .reachable = true};
    ir_span_t span = function->span;
    span.implied = true;
    bool ok = scratch != nullptr;
    for (size_t p = 0; ok && p < th_func_nparams(signature); p++) {
        const th_param *parameter = th_func_param(signature, p);
        th_type *arguments = parameter->mode == TH_CONSUME
            ? n00bb_wrapper_arguments_signature(parameter->type) : nullptr;
        if (!arguments) continue;
        th_type *representation = th_type_definition(types, parameter->type);
        ir_value_t *input = p < function->n_params ? function->params[p] : nullptr;
        ir_instr_t *cast = representation && input ? ir_lower_emit_instruction(&context, IR_OP_NOMINAL_CAST, span) : nullptr;
        ok = cast && ir_lower_set_temp_dest(&context, cast, CORE_STRING_STATIC("__wrap_owned_slots_"), representation)
            && ir_instr_operand_value(cast, input) && ir_type_define(module, parameter->type, representation);
        core_list_t(n00bb_ir_value_ptr_t) slots = core_list_new(n00bb_ir_value_ptr_t);
        for (size_t s = 0; ok && s < th_func_nparams(arguments); s++) {
            const th_param *slot = th_func_param(arguments, s);
            ir_instr_t *extract = ir_lower_emit_instruction(&context, IR_OP_EXTRACT, span);
            ok = extract && ir_lower_set_temp_dest(&context, extract, CORE_STRING_STATIC("__wrap_owned_slot_"), th_ind(types, 0, slot->type))
                && ir_instr_operand_value(extract, cast->dest)
                && ir_instr_operand_name(extract, th_record_member(representation, s)->name)
                && ir_annot_set_bool(ir_module_ctx(module), &extract->annots, N00BB_WRAP_SLOT_ACCESS_KEY, true);
            ir_value_t *address = ok ? extract->dest : nullptr;
            if (ok && slot->mode == TH_CONSUME) {
                core_buffer_t name = {0};
                core_buffer_printf(&name, "__wrap_owned_%zu_%zu", p, s);
                ir_local_t *owner = ir_local_add(function, core_buffer_string(&name), slot->type);
                name.byte_len = 0;
                core_buffer_printf(&name, "%.*s[%zu]", (int)input->name.u8_bytes, input->name.data, s);
                if (owner) { owner->synthetic = true; owner->source_name = ir_strdup(ir_module_ctx(module), core_buffer_string(&name)); }
                core_buffer_release(&name);
                ir_value_t *value = owner ? n00bb_emit_indirect_read(&context, address, slot->type, span) : nullptr;
                ir_instr_t *copy = value ? ir_lower_emit_instruction(&context, IR_OP_COPY, span) : nullptr;
                ok = copy && ir_instr_set_dest_local(copy, owner) && ir_instr_operand_value(copy, value)
                    && ir_annot_set(ir_module_ctx(module), &owner->annots,
                        (ir_annot_t){.key = N00BB_BINDING_MODE_KEY, .kind = IR_ANNOT_INT, .i = {.mag = TH_CONSUME}});
                ir_instr_t *take = ok ? ir_lower_emit_instruction(&context, IR_OP_ADDRESS_OF, span) : nullptr;
                ok = take && ir_lower_set_temp_dest(&context, take, CORE_STRING_STATIC("__wrap_owned_address_"), th_ind(types, 0, slot->type))
                    && ir_instr_operand_local(take, owner);
                address = ok ? take->dest : nullptr;
            }
            if (ok) core_list_push(slots, address);
        }
        ir_instr_t *aggregate = ok ? ir_lower_emit_instruction(&context, IR_OP_AGGREGATE, span) : nullptr;
        ok = aggregate && ir_lower_set_temp_dest(&context, aggregate, CORE_STRING_STATIC("__wrap_owned_arguments_"), parameter->type);
        for (size_t s = 0; ok && s < slots.len; s++) ok = ir_instr_operand_value(aggregate, slots.data[s]);
        core_list_free(slots);
        if (ok) ir_value_replace_uses(function, input, aggregate->dest, keep_owned_parameter_initialization, scratch);
    }
    uint32_t at = 0;
    while (ok && scratch->n_instrs) ok = ir_instr_move(scratch->instrs[0], entry, at++);
    return ok && ir_block_erase(scratch)
        && ir_annot_set_bool(ir_module_ctx(module), &function->annots, N00BB_WRAP_OWNED_PARAMETERS_KEY, true);
}

ir_value_t *
n00bb_emit_wrapper_argument_access(ir_lower_context_t *context,
    ir_value_t *receiver, ir_value_t *index, ir_value_t *written,
    th_type *result_type, ir_span_t span)
{
    th_type *signature = receiver ? n00bb_wrapper_arguments_signature(receiver->type) : nullptr;
    ir_instr_t *literal = index && index->def && index->def->op == IR_OP_CONST
        && index->def->n_operands == 1 && index->def->operands[0].kind == IR_OPD_CONST
        && !index->def->operands[0].lit.is_float && !index->def->operands[0].lit.text.data
        && !index->def->operands[0].lit.i.neg ? index->def : nullptr;
    uint64_t position = 0;
    if (!signature || !index) return nullptr;
    th_type *held = th_resolve(receiver->type);
    if (th_kind_of(held) == TH_INDIRECTION) {
        receiver = n00bb_emit_indirect_read(context, receiver, th_ind_referent(held), span);
        if (!receiver) return nullptr;
    }
    if (literal && literal->operands[0].lit.i.mag <= UINT64_MAX) position = literal->operands[0].lit.i.mag;
    else {
        ir_abcd_range_t range = {0};
        if (!n00bb_integer_range(context->function, index, nullptr, &range)
            || range.seen.lo != range.seen.hi || range.seen.lo < 0
            || (ir_uint_t)range.seen.hi > UINT64_MAX) return nullptr;
        position = range.seen.lo;
    }
    if (position >= th_func_nparams(signature)) return nullptr;
    const th_param *slot = th_func_param(signature, position);
    th_ctx *types = ir_module_types(context->module);
    if ((written && slot->mode == TH_VIEW)
        || !th_match(result_type, written ? th_nil(types) : slot->type)) {
        return nullptr;
    }
    th_type *type = n00bb_wrapper_arguments_type(types, signature);
    th_type *representation = type ? th_type_definition(types, type) : nullptr;
    if (!representation || !ir_type_define(context->module, type, representation)) return nullptr;
    ir_instr_t *cast = ir_lower_emit_instruction(context, IR_OP_NOMINAL_CAST, span);
    ir_value_t *record = cast && ir_lower_set_temp_dest(context, cast,
        CORE_STRING_STATIC("__wrap_slots_"), representation)
        && ir_instr_operand_value(cast, receiver) ? cast->dest : nullptr;
    ir_instr_t *extract = record ? ir_lower_emit_instruction(context, IR_OP_EXTRACT, span) : nullptr;
    bool ok = extract && ir_lower_set_temp_dest(context, extract,
        CORE_STRING_STATIC("__wrap_slot_"), th_ind(types, 0, slot->type))
        && ir_instr_operand_value(extract, record)
        && ir_instr_operand_name(extract, th_record_member(representation, position)->name)
        && ir_annot_set_bool(ir_module_ctx(context->module), &extract->annots, N00BB_WRAP_SLOT_ACCESS_KEY, true);
    ir_value_t *owner = ok && slot->mode == TH_CONSUME
        ? n00bb_wrapper_argument_owner(context, receiver, position) : nullptr;
    if (owner) ok = ir_annot_set(ir_module_ctx(context->module), &extract->dest->annots,
        (ir_annot_t){.key = N00BB_SOURCE_LOCAL_KEY, .kind = IR_ANNOT_VALUE, .v = owner});
    if (ok && slot->mode == TH_VIEW) {
        core_buffer_t name = {0};
        core_buffer_printf(&name, "argument %llu", (unsigned long long)position);
        ok = ir_annot_set(ir_module_ctx(context->module), &extract->dest->annots,
            (ir_annot_t){.key = N00BB_WRAP_VIEW_SLOT_KEY, .kind = IR_ANNOT_STR,
                .s = ir_strdup(ir_module_ctx(context->module), core_buffer_string(&name))});
        core_buffer_release(&name);
    }
    if (!ok) return nullptr;
    if (!written) return n00bb_emit_indirect_read(context, extract->dest, slot->type, span);
    if (!ir_type_eq(context->module, written->type, slot->type)) {
        if (!is_integer_type(written->type) || !is_integer_type(slot->type)) return nullptr;
        written = n00bb_widen_integer_operand(context, written, slot->type, span);
        if (!written) return nullptr;
    }
    ir_instr_t *store = ir_lower_emit_instruction(context, IR_OP_STORE, span);
    ok = store && ir_instr_operand_value(store, extract->dest) && ir_instr_operand_value(store, written);
    ir_instr_t *nil = ok ? ir_lower_emit_instruction(context, IR_OP_NIL, span) : nullptr;
    return nil && ir_lower_set_temp_dest(context, nil, CORE_STRING_STATIC("__wrap_written_"), result_type)
        ? nil->dest : nullptr;
}

static bool
handler_expand_descriptor(parse_grammar_t *grammar, core_translation_unit_t *definition,
                            const n00bb_wrap_clause_t *clause, parse_tree_t *node, size_t arguments,
                            parse_sym_entry_t *descriptor, parse_sym_entry_t *const *parameters, ir_func_t *target, size_t first)
{
    if (!clause->descriptor.data || !node || core_tree_is_leaf(node)) return true;
    for (size_t i = 0; i < core_tree_num_children(node); i++) {
        parse_tree_t *child = core_tree_child(node, i);
        if (core_tree_num_children(child) == 4
            && parse_tree_leaf_is(core_tree_child(child, 1), CORE_STRING_STATIC("["))
            && handler_descriptor_args(core_tree_child(child, 0), clause->descriptor, descriptor)) {
            core_string_t index = handler_identifier(core_tree_child(child, 2));
            size_t position = 0;
            bool literal = index.u8_bytes != 0;
            for (size_t c = 0; literal && c < index.u8_bytes; c++) {
                unsigned digit = (unsigned char)index.data[c] - '0';
                literal = digit < 10 && position <= (SIZE_MAX - digit) / 10;
                if (literal) position = position * 10 + digit;
            }
            if (!literal) return n00bb_wrap_error(definition, child, true,
                CORE_STRING_STATIC("descriptor argument indices currently require an integer literal"));
            if (position >= arguments) return n00bb_wrap_error(definition, child, false,
                CORE_STRING_STATIC("descriptor argument index is outside the selected signature"));
            parse_tree_t *replacement = handler_argument_syntax(grammar, position,
                nt_is(grammar, child, CORE_STRING_STATIC("place")), parse_tree_find_first_terminal(child));
            if (!replacement || !handler_bind_argument_reference(replacement, parameters[position])
                || !core_tree_set_child(node, i, replacement)) return false;
            th_mode mode = th_func_param(th_resolve(descriptor->type), position)->mode;
            if (mode == TH_IN || mode == TH_VIEW) {
                if (nt_is(grammar, child, CORE_STRING_STATIC("place"))) {
                    if (mode == TH_VIEW) return n00bb_wrap_error(definition, child, false,
                        CORE_STRING_STATIC("a view argument cannot be rebound"));
                    core_list_push(tu_state(definition)->restored_wrapper_templates, child);
                    continue;
                }
                parse_tree_t *primary = n00bb_find_node(grammar, replacement, CORE_STRING_STATIC("primary"));
                n00bb_node_facts_t *facts = primary ? core_arena_alloc(&tu_state(definition)->semantic_values, sizeof(*facts)) : nullptr;
                if (!facts) return false;
                facts->wrapper_arguments = descriptor->type;
                facts->wrapper_argument_start = first;
                facts->wrapper_argument_position = position;
                facts->wrapper_argument_indexed = true;
                facts->wrapper_argument_symbols = core_arena_alloc(&tu_state(definition)->semantic_values, sizeof(*parameters));
                if (!facts->wrapper_argument_symbols) return false;
                facts->wrapper_argument_symbols[0] = parameters[position];
                parse_tree_set_frontend_data(primary, facts);
            }
            core_list_push(tu_state(definition)->restored_wrapper_templates, child);
            continue;
        }
        if (handler_descriptor_args(child, clause->descriptor, descriptor)) {
            parse_tree_t *replacement = handler_arguments_syntax(grammar, definition, descriptor, first, parameters,
                parse_tree_find_first_terminal(child));
            if (!replacement || !core_tree_set_child(node, i, replacement)) return false;
            core_list_push(tu_state(definition)->restored_wrapper_templates, child);
            continue;
        }
        if (core_tree_num_children(child) == 3
            && parse_tree_leaf_is(core_tree_child(child, 1), CORE_STRING_STATIC("."))
            && handler_descriptor_reference(core_tree_child(child, 0), clause->descriptor, descriptor)) {
            core_string_t property = parse_tree_leaf_text(core_tree_child(child, 2));
            if ((clause->storage == N00BB_STORAGE_ALLOCATE && core_string_eq(property, CORE_STRING_STATIC("request")))
                || (clause->storage == N00BB_STORAGE_RELEASE && core_string_eq(property, CORE_STRING_STATIC("allocation")))) {
                if (nt_is(grammar, child, CORE_STRING_STATIC("place")))
                    return n00bb_wrap_error(definition, child, false,
                        CORE_STRING_STATIC("an allocation request cannot be rebound"));
                parse_tree_t *replacement = handler_argument_syntax(grammar, 0, false,
                    parse_tree_find_first_terminal(child));
                if (!replacement || !handler_bind_argument_reference(replacement, parameters[0])
                    || !core_tree_set_child(node, i, replacement)) return false;
                core_list_push(tu_state(definition)->restored_wrapper_templates, child);
                continue;
            }
            parse_tree_t *replacement = handler_descriptor_metadata(grammar, definition, property,
                target, descriptor->type, parse_tree_find_first_terminal(child));
            if (!replacement) return n00bb_wrap_error(definition, child, false,
                CORE_STRING_STATIC("a wrapper descriptor exposes args, symbol, signature, and site"));
            if (!core_tree_set_child(node, i, replacement)) return false;
            core_list_push(tu_state(definition)->restored_wrapper_templates, child);
            continue;
        }
        if ((nt_is(grammar, child, CORE_STRING_STATIC("primary"))
                || nt_is(grammar, child, CORE_STRING_STATIC("place"))
                || nt_is(grammar, child, CORE_STRING_STATIC("assign-target")))
            && handler_descriptor_reference(child, clause->descriptor, descriptor))
            return n00bb_wrap_error(definition, child, false,
                CORE_STRING_STATIC("a wrapper descriptor cannot be copied, returned, or rebound"));
        if (!handler_expand_descriptor(grammar, definition, clause, child, arguments, descriptor, parameters, target, first)) return false;
    }
    return true;
}

static bool
handler_storage_environment(parse_grammar_t *grammar, core_translation_unit_t *definition,
                              parse_tree_t *node, parse_scope_t *scope, parse_scope_t *fields)
{
    if (!node) return true;
    {
        core_string_t name = handler_identifier(node);
        parse_node_resolution_t resolution = parse_tree_resolution(node);
        parse_sym_entry_t *symbol = resolution.kind == PARSE_NODE_RESOLUTION_SYMBOL
            ? resolution.target.symbol : parse_tree_sym(node);
        if (symbol) symbol = canonical_symbol(symbol);
        bool local = false;
        for (parse_scope_t *at = symbol ? symbol->scope : nullptr; at; at = at->parent)
            if (at == scope) local = true;
        parse_sym_entry_t *declared = name.data ? parse_symtab_lookup_in(fields, name) : nullptr;
        bool primary = nt_is(grammar, node, CORE_STRING_STATIC("primary"));
        bool field = symbol ? symbol->is_field && symbol->scope == fields
            : primary && declared && declared->is_field;
        bool self = nt_is(grammar, node, CORE_STRING_STATIC("primary"))
            && core_string_eq(name, CORE_STRING_STATIC("self"));
        if (!local && (field || self))
            return n00bb_wrap_error(definition, node, false,
                CORE_STRING_STATIC("allocation handlers have no self or wrapper fields before storage exists"));
    }
    for (size_t c = 0; c < core_tree_num_children(node); c++)
        if (!handler_storage_environment(grammar, definition, core_tree_child(node, c), scope, fields)) return false;
    return true;
}

static bool
handler_prime_type(n00bb_tu_state_t *state, parse_tree_t *node, th_type *type)
{
    if (!node || !type) return false;
    parse_tree_set_type(node, type);
    core_dict_put(&state->declarations_typed_ahead, node, node);
    return true;
}

static bool
handler_array_shape(n00bb_tu_state_t *state, parse_sym_entry_t *symbol, th_type *type,
                    const ir_shape_t *source)
{
    th_type *element = th_resolve(type);
    uint32_t rank = 0;
    while (th_kind_of(element) == TH_SEQUENCE) { rank++; element = th_resolve(th_seq_elem(element)); }
    if (!rank) return true;
    ir_ctx_t *context = state->link_analysis->ir_context;
    ir_shape_t *shape = ir_shape_new(context, element, rank);
    ir_shape_storage_t storage = {0};
    if (source && !ir_shape_storage(source, &storage)) return false;
    for (uint32_t d = 0; shape && d < rank; d++) {
        ir_shape_extent_t extent = {.kind = IR_SHAPE_EXTENT_UNRESOLVED};
        if (source && !ir_shape_extent(source, d, &extent)) return false;
        if (extent.kind == IR_SHAPE_EXTENT_RUNTIME || extent.expression || extent.value) {
            if (d < storage.flat_prefix_rank) return false;
            extent = (ir_shape_extent_t){.kind = IR_SHAPE_EXTENT_UNRESOLVED};
        }
        if (!ir_shape_set_extent(shape, d, extent)) return false;
    }
    return shape && ir_shape_set_storage(shape, storage.flat_prefix_rank, true)
        && measure_static_shape_prefix(shape, storage.flat_prefix_rank)
        && parse_sym_set_binding(symbol, CORE_STRING_STATIC("ir.array-shape"), shape);
}

static const char *
handler_mode(th_mode mode)
{
    return mode == TH_OUT ? "out " : mode == TH_INOUT ? "modify "
        : mode == TH_CONSUME ? "consume " : mode == TH_VIEW ? "view " : "";
}

static bool
handler_alias(core_translation_unit_t *definition, parse_tree_t *function,
               core_string_t name, parse_sym_entry_t *parameter)
{
    n00bb_tu_state_t *state = tu_state(definition);
    parse_symtab_t *symtab = state->annotations->symtab;
    parse_scope_t *previous = parse_symtab_current_scope(symtab, CORE_STRING_STATIC(""));
    parse_scope_t *scope = parse_symtab_scope_for_node(symtab, function);
    if (!scope) return false;
    parse_symtab_enter_scope_all(symtab, scope);
    parse_sym_entry_t *alias = parse_symtab_add(symtab, CORE_STRING_STATIC(""), name, PARSE_SYM_PARAM, nullptr);
    bool ok = alias && parse_sym_set_binding_origin(alias, parameter);
    if (ok) {
        alias->type = parameter->type;
        alias->mode = parameter->mode;
        alias->has_mode = parameter->has_mode;
        alias->mutability = parameter->mutability;
        alias->decl_node = parameter->decl_node;
    }
    parse_symtab_enter_scope_all(symtab, previous);
    return ok;
}

static ir_func_t *
handler_self_view(n00bb_link_analysis_t *analysis, core_translation_unit_t *definition,
                    ir_func_t *operation, th_type *receiver, th_type *base)
{
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    if (!base) {
        base = receiver;
        while (n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, base, nullptr)))
            base = th_named_arg(th_resolve(base), 0)->type;
    }
    th_param parameter = {.type = receiver, .mode = TH_IN};
    th_type *signature = th_func_with_error(types, base, th_nil(types), &parameter, 1, nullptr, nullptr, 0);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_view_%016llx", (unsigned long long)th_hash(types, signature));
    ir_func_t *view = ir_func_find(operation->owner, core_buffer_string(&name));
    if (!view) {
        view = ir_func_add(operation->owner, core_buffer_string(&name), signature, IR_LINK_INTERNAL);
        n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, definition);
        ir_lower_context_t body = view ? n00bb_wrapper_body(analysis, definition, view, lower) : (ir_lower_context_t){0};
        ir_value_t *value = view ? ir_param_add(view, CORE_STRING_STATIC("self"), receiver) : nullptr;
        value = n00bb_wrapper_receiver(&body, value, base, operation->span);
        ir_instr_t *ret = value ? ir_instr_add(body.block, IR_OP_RETURN) : nullptr;
        bool ok = ret && ir_instr_operand_value(ret, value)
            && ir_annot_set(analysis->ir_context, &view->annots,
                (ir_annot_t){.key = N00BB_WRAP_HANDLER_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = receiver});
        core_free(lower);
        if (!ok) view = nullptr;
    }
    core_buffer_release(&name);
    return view;
}

static bool
handler_view_binding(core_translation_unit_t *definition, ir_func_t *view)
{
    n00bb_tu_state_t *state = tu_state(definition);
    parse_sym_entry_t *existing = parse_symtab_lookup_in(module_scope(state), view->name);
    if (existing) return true;
    parse_tree_t *root = n00bb_wrap_parse_tree(state->grammar,
        CORE_STRING_STATIC("private func projection(self: uint) -> uint {}"));
    parse_tree_t *function = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("func-def"));
    parse_tree_t *top = n00bb_find_node(state->grammar, root, CORE_STRING_STATIC("top-level-stmt"));
    bool ok = function && handler_set_identifier(function, CORE_STRING_STATIC("projection"), view->name)
        && n00bb_semantic_generated_declaration(definition, top, false);
    parse_tree_t *parameter = n00bb_find_node(state->grammar, function, CORE_STRING_STATIC("pos-param"));
    parse_sym_entry_t *symbol = ok ? parse_tree_sym(function) : nullptr;
    parse_sym_entry_t *input = ok ? parse_tree_sym(parameter) : nullptr;
    if (symbol && input) {
        symbol->type = view->type;
        symbol->is_synthetic = true;
        input->is_synthetic = true;
        input->type = th_func_param(th_resolve(view->type), 0)->type;
        handler_prime_type(state, child_nt(state->grammar, parameter, CORE_STRING_STATIC("type-spec")), input->type);
        ok = parse_sym_set_binding(symbol, N00BB_WRAP_FUNCTION_BINDING_KEY, view);
    } else ok = false;
    if (root) core_list_push(state->restored_wrapper_templates, root);
    return ok;
}

static void
handler_rename(parse_tree_t *node, core_string_t old, core_string_t name)
{
    if (!node || core_tree_is_leaf(node)) return;
    handler_set_identifier(node, old, name);
    for (size_t i = 0; i < core_tree_num_children(node); i++) handler_rename(core_tree_child(node, i), old, name);
}

static bool
handler_receiver(core_translation_unit_t *definition, parse_tree_t *node, parse_sym_entry_t *self)
{
    core_string_t name = handler_identifier(node);
    parse_scope_t *scope = nullptr;
    for (parse_tree_t *at = node; at && !scope; at = parse_tree_parent(at)) scope = parse_tree_scope(at);
    parse_sym_entry_t *symbol = scope && name.data ? parse_symtab_lookup_visible(
        tu_state(definition)->annotations->symtab, scope, CORE_STRING_STATIC(""), name, node) : nullptr;
    return symbol && canonical_symbol(symbol) == canonical_symbol(self);
}

static bool
handler_internal_self(n00bb_link_analysis_t *analysis, core_translation_unit_t *definition,
                        ir_func_t *operation, parse_tree_t *node, bool constructor,
                        th_type *receiver, parse_sym_entry_t *self, th_type *forward, th_type *project,
                        const handler_parameter_t *parameters, size_t fields, th_type *record)
{
    if (!node || core_tree_is_leaf(node)) return true;
    parse_grammar_t *grammar = analysis->grammar;
    core_string_t callee = nt_is(grammar, node, CORE_STRING_STATIC("postfix-expr"))
        && core_tree_num_children(node) > 1 ? handler_identifier(core_tree_child(node, 0)) : (core_string_t){0};
    bool next = core_string_eq(callee, CORE_STRING_STATIC("next"))
        || core_string_eq(callee, CORE_STRING_STATIC("$wrap_next_default"));
    if (next && !constructor) return true;
    if (next) project = forward;
    for (size_t c = 0; c < core_tree_num_children(node); c++) {
        parse_tree_t *child = core_tree_child(node, c), *replacement = nullptr;
        bool member = core_tree_num_children(child) == 3
            && parse_tree_leaf_is(core_tree_child(child, 1), CORE_STRING_STATIC("."))
            && handler_receiver(definition, core_tree_child(child, 0), self);
        core_string_t field = member ? parse_tree_leaf_text(core_tree_child(child, 2)) : (core_string_t){0};
        if (member) {
            for (size_t f = 0; f < fields; f++) {
                if (!parameters[f].field
                    || !core_string_eq(th_record_member(th_resolve(record), parameters[f].argument)->name, field)) continue;
                replacement = handler_argument_syntax(grammar, f, nt_is(grammar, child, CORE_STRING_STATIC("place")), parse_tree_find_first_terminal(child));
                if (replacement) handler_replace_names(replacement, f + 1, parameters);
                break;
            }
        }
        bool bare = (nt_is(grammar, child, CORE_STRING_STATIC("postfix-expr")) || nt_is(grammar, child, CORE_STRING_STATIC("place")))
            && core_tree_num_children(child) == 1 && handler_receiver(definition, child, self);
        bool assigns = c == 0 && (nt_is(grammar, node, CORE_STRING_STATIC("assign-stmt"))
            || nt_is(grammar, node, CORE_STRING_STATIC("binop-assign-stmt")));
        bool wrapped = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, receiver, nullptr)) != nullptr;
        th_type *owner = receiver;
        if (member && !replacement) {
            while (n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, owner, nullptr))) {
                th_type *layout = th_fields_record(ir_ctx_types(analysis->ir_context), owner);
                if (layout && th_record_lookup(th_resolve(layout), field)) break;
                owner = th_named_arg(th_resolve(owner), 0)->type;
            }
        }
        if (!replacement && wrapped && ((member && !th_same_type(owner, receiver)) || (bare && !assigns))) {
            ir_func_t *view = handler_self_view(analysis, definition, operation, receiver, member ? owner : project);
            if (!view || !handler_view_binding(definition, view)) return false;
            core_buffer_t source = {0};
            core_buffer_printf(&source, "func pending() { return wrapSelf(self)%s%.*s }",
                member ? "." : "", (int)field.u8_bytes, field.data);
            parse_tree_t *root = n00bb_wrap_parse_tree(grammar, core_buffer_string(&source));
            core_buffer_release(&source);
            parse_tree_t *call = n00bb_find_node(grammar, root, CORE_STRING_STATIC("postfix-expr"));
            replacement = call ? parse_tree_clone(call) : nullptr;
            parse_tree_free(root);
            if (replacement) {
                handler_rename(replacement, CORE_STRING_STATIC("wrapSelf"), view->name);
                handler_rename(replacement, CORE_STRING_STATIC("self"), handler_identifier(member ? core_tree_child(child, 0) : child));
            }
        }
        if (replacement) {
            if (!core_tree_set_child(node, c, replacement)) return false;
            handler_copy_location(replacement, parse_tree_find_first_terminal(child));
            core_list_push(tu_state(definition)->restored_wrapper_templates, child);
        } else if (!member && !handler_internal_self(analysis, definition, operation, child, constructor,
                receiver, self, forward, project, parameters, fields, record)) return false;
    }
    return true;
}

static bool
handler_affine(core_translation_unit_t *definition, ir_func_t *function, bool initializing)
{
    uint8_t *counts = core_alloc_array(uint8_t, function->n_blocks);
    uint8_t *incoming = core_alloc_array(uint8_t, function->n_blocks);
    if (!counts || !incoming) { core_free(counts); core_free(incoming); return false; }
    bool ok = true;
    for (uint32_t b = 0; b < function->n_blocks; b++) {
        counts[b] = 0;
        incoming[b] = 0;
        ir_block_t *block = function->blocks[b];
        for (uint32_t i = 0; i < block->n_instrs; i++) {
            ir_instr_t *instruction = block->instrs[i];
            for (uint32_t o = 0; o < instruction->n_operands; o++) {
                ir_value_t *value = ir_operand_value(&instruction->operands[o]);
                if (!value || value->kind != IR_VAL_PARAM || !ir_annot_get(&value->annots, HANDLER_NEXT)) continue;
                if (instruction->op == IR_OP_CALL && !o) { if (counts[b] < 2) counts[b]++; }
                else {
                    n00bb_report(core_translation_unit_diagnostics(definition), definition, N00B_DIAG_WRAPPER_DECLARATION,
                        n00bb_span_location(instruction->span), N00B_TEXT_WRAPPER_DETAIL,
                        N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("next may only be invoked directly; it cannot be copied, captured, or stored"))));
                    ok = false;
                }
            }
        }
    }
    if (function->n_blocks) incoming[0] = 1;
    bool changed = true;
    while (ok && changed) {
        changed = false;
        for (uint32_t b = 0; b < function->n_blocks; b++) {
            if (!incoming[b]) continue;
            unsigned outgoing = counts[b] == 0 ? incoming[b]
                : counts[b] == 1 ? (incoming[b] & 1) << 1 | ((incoming[b] & 6) ? 4 : 0) : 4;
            if (outgoing & 4) {
                n00bb_report(core_translation_unit_diagnostics(definition), definition, N00B_DIAG_WRAPPER_DECLARATION,
                    n00bb_span_location(function->span), N00B_TEXT_WRAPPER_DETAIL,
                    N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("next can be invoked at most once on an execution path"))));
                ok = false;
                break;
            }
            ir_block_t *block = function->blocks[b];
            ir_instr_t *terminator = block->n_instrs ? block->instrs[block->n_instrs - 1] : nullptr;
            if (initializing && terminator && terminator->op == IR_OP_RETURN && outgoing != 2) {
                n00bb_report(core_translation_unit_diagnostics(definition), definition, N00B_DIAG_WRAPPER_UNSUPPORTED,
                    n00bb_span_location(function->span), N00B_TEXT_WRAPPER_DETAIL,
                    N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("an initialization handler must forward exactly once on every return"))));
                ok = false;
                break;
            }
            for (uint32_t s = 0; terminator && s < ir_succ_count(terminator); s++) {
                ir_block_t *next = ir_succ_at(terminator, s);
                if (!next || (incoming[next->index] | outgoing) == incoming[next->index]) continue;
                incoming[next->index] |= outgoing;
                changed = true;
            }
        }
    }
    core_free(counts);
    core_free(incoming);
    return ok;
}

static bool
handler_bind_next(core_translation_unit_t *definition,
                   ir_func_t *function, ir_func_t *target, bool initializing)
{
    if (!handler_affine(definition, function, initializing)) return false;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *call = function->blocks[b]->instrs[i];
            ir_value_t *callee = call->op == IR_OP_CALL && call->n_operands ? ir_operand_value(&call->operands[0]) : nullptr;
            ir_annot_t *next = callee && callee->kind == IR_VAL_PARAM ? ir_annot_get(&callee->annots, HANDLER_NEXT) : nullptr;
            if (!next) continue;
            call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = ir_func_address(target->owner, target)};
            ir_instr_use_added(call, 0);
            if (!ir_annot_set(ir_module_ctx(function->owner), &call->annots,
                    (ir_annot_t){.key = N00BB_WRAP_CHAIN_KEY, .kind = IR_ANNOT_VALUE,
                        .v = ir_func_address(target->owner, target)})) return false;
        }
    return true;
}

static bool
handler_continuation(n00bb_link_analysis_t *analysis, ir_func_t *helper, ir_func_t *continuation)
{
    ir_value_t *context = nullptr;
    for (uint32_t p = 0; p < helper->n_params; p++)
        if (ir_annot_get(&helper->params[p]->annots, N00BB_WRAP_CALL_CONTEXT_KEY)) context = helper->params[p];
    for (uint32_t b = 0; continuation && context && b < helper->n_blocks; b++)
        for (uint32_t i = 0; i < helper->blocks[b]->n_instrs; i++) {
            ir_instr_t *call = helper->blocks[b]->instrs[i];
            if (call->op != IR_OP_CALL || !ir_annot_get(&call->annots, N00BB_WRAP_CHAIN_KEY)) continue;
            call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                .value = ir_func_address(continuation->owner, continuation)};
            for (uint32_t p = 0; p < helper->n_params; p++)
                if (ir_annot_get(&helper->params[p]->annots, N00BB_WRAP_CALL_CAPTURE_KEY)
                    && !ir_instr_operand_value(call, helper->params[p])) return false;
            if (!ir_instr_operand_value(call, context)
                || !ir_instr_set_call_signature(call, continuation->type)
                || !ir_annot_set(analysis->ir_context, &call->annots,
                    (ir_annot_t){.key = N00BB_WRAP_CHAIN_KEY, .kind = IR_ANNOT_VALUE,
                        .v = ir_func_address(continuation->owner, continuation)})) return false;
            ir_instr_uses_changed(call);
        }
    return true;
}

static th_type *
handler_filter_type(core_translation_unit_t *definition,
                    const n00bb_wrap_declaration_t *wrapper,
                    parse_tree_t *syntax, th_type *inner)
{
    n00bb_tu_state_t *state = tu_state(definition);
    if (!n00bb_semantic_type_template(definition, syntax, wrapper->declaration)) return nullptr;
    core_list_t(n00bb_typevar_binding_t) variables = core_list_new(n00bb_typevar_binding_t);
    signature_typevars_for_symbol(wrapper->symbol, &variables);
    th_type *parameter = nullptr;
    for (size_t v = 0; v < variables.len; v++)
        if (core_string_eq(variables.data[v].name, CORE_STRING_STATIC("Inner"))) parameter = variables.data[v].type;
    core_list_free(variables);
    th_type *filter = parse_tree_type(syntax);
    if (!parameter || !filter) return nullptr;
    th_member members[] = {
        {.name = CORE_STRING_STATIC("__wrap_requirement_inner"), .type = parameter},
        {.name = CORE_STRING_STATIC("__wrap_filter"), .type = filter},
    };
    th_type *carrier = th_type_clone_fresh(state->types, th_record(state->types, members, 2));
    carrier = carrier ? th_resolve(carrier) : nullptr;
    th_type *bound = nullptr, *result = nullptr;
    for (size_t m = 0; carrier && m < th_record_len(carrier); m++) {
        const th_member *member = th_record_member(carrier, m);
        if (core_string_eq(member->name, CORE_STRING_STATIC("__wrap_requirement_inner"))) bound = member->type;
        else result = member->type;
    }
    return bound && result && th_match(bound, inner) ? result : nullptr;
}

bool
n00bb_wrap_bindings(parse_grammar_t *grammar, const n00bb_wrap_clause_t *clause,
                     const ir_func_t *target, th_type *signature, uint32_t participant, parse_tree_t **aliases, bool *matches)
{
    size_t count = th_func_nparams(th_resolve(signature));
    bool *covered = core_alloc_array(bool, count);
    if (count && !covered) return false;
    for (size_t p = 0; p < count; p++) { covered[p] = false; if (aliases) aliases[p] = nullptr; }
    *matches = true;
    bool open[2] = {!clause->signature, !clause->signature};
    size_t positional = 0;
    for (size_t section = 0; clause->signature && section < 2; section++) {
        parse_tree_t *group = child_nt(grammar, clause->signature, section
            ? CORE_STRING_STATIC("wrapper-key-bindings") : CORE_STRING_STATIC("wrapper-pos-bindings"));
        core_list_t(parse_tree_ptr_t) bindings = core_list_new(parse_tree_ptr_t);
        n00bb_collect_nodes(grammar, group, CORE_STRING_STATIC("wrapper-binding"), &bindings);
        for (size_t b = 0; b < bindings.len; b++) {
            parse_tree_t *binding = bindings.data[b];
            bool all = core_string_eq(first_token_text(binding), CORE_STRING_STATIC("***"));
            if (all || core_string_eq(first_token_text(binding), CORE_STRING_STATIC("..."))) {
                if (open[section] || b + 1 != bindings.len || (all && !section
                        && child_nt(grammar, clause->signature, CORE_STRING_STATIC("wrapper-key-bindings")))) *matches = false;
                open[section] = true;
                if (all) open[0] = open[1] = true;
                continue;
            }
            parse_tree_t *alias = child_nt(grammar, binding, CORE_STRING_STATIC("pos-param"));
            if (!alias) alias = child_nt(grammar, binding, CORE_STRING_STATIC("default-param"));
            core_string_t name = alias ? n00bb_parameter_name(alias) : first_token_text(binding);
            if (section && n00bb_wrap_constructor(clause)) continue;
            int64_t p = section ? n00bb_parameter_named(target, name) : (int64_t)positional++;
            if (!section && participant < count)
                p = p == 0 ? participant : (uint64_t)p <= participant ? p - 1 : p;
            if (section && p < 0 && (clause->storage == N00BB_STORAGE_ALLOCATE || clause->storage == N00BB_STORAGE_RELEASE)) continue;
            if ((!alias && !core_string_eq(name, CORE_STRING_STATIC("_"))) || p < 0 || (uint64_t)p >= count || covered[p]) { *matches = false; continue; }
            covered[p] = true;
            if (aliases && !core_string_eq(name, CORE_STRING_STATIC("_"))) aliases[p] = alias;
        }
        core_list_free(bindings);
    }
    for (size_t p = 0; p < count; p++)
        if (!covered[p] && !open[ir_func_parameter_is_optional(target, p) ? 1 : 0]) *matches = false;
    core_free(covered);
    return true;
}

static th_type *
handler_constructor_inputs(n00bb_link_analysis_t *analysis, ir_func_t *operation)
{
    ir_annot_t *owner = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    th_type *reference = owner ? n00bb_reference_definition(types, owner->t) : nullptr;
    th_type *fields = reference ? th_type_definition(types, th_ind_referent(reference)) : nullptr;
    return fields ? th_record_lookup(th_resolve(fields), CORE_STRING_STATIC("__wrap_config")) : nullptr;
}

static bool
handler_signature_matches(n00bb_link_analysis_t *analysis, core_translation_unit_t *definition,
                           const n00bb_wrap_declaration_t *wrapper,
                           const n00bb_wrap_clause_t *clause, ir_func_t *target, th_type *signature, uint32_t participant, th_type *inner_override, bool *matches)
{
    *matches = true;
    if (!clause->signature) return true;
    signature = th_resolve(signature);
    size_t count = th_func_nparams(signature);
    parse_tree_t **aliases = core_alloc_array(parse_tree_t *, count);
    bool ok = (!count || aliases) && n00bb_wrap_bindings(analysis->grammar, clause, target, signature, participant, aliases, matches);
    th_type *inner = inner_override ? inner_override : th_func_param(signature, participant)->type;
    for (size_t p = 0; ok && *matches && p < count; p++) {
        parse_tree_t *alias = aliases[p];
        if (!alias) continue;
        core_string_t word = first_token_text(alias);
        th_mode mode = TH_IN;
        bool explicit = true;
        if (core_string_eq(word, CORE_STRING_STATIC("view"))) mode = TH_VIEW;
        else if (core_string_eq(word, CORE_STRING_STATIC("out"))) mode = TH_OUT;
        else if (core_string_eq(word, CORE_STRING_STATIC("modify"))) mode = TH_INOUT;
        else if (core_string_eq(word, CORE_STRING_STATIC("consume"))) mode = TH_CONSUME;
        else if (!core_string_eq(word, CORE_STRING_STATIC("in"))) explicit = false;
        const th_param *actual = th_func_param(signature, p);
        if (explicit && actual->mode != mode) { *matches = false; break; }
        parse_tree_t *syntax = child_nt(analysis->grammar, alias, CORE_STRING_STATIC("type-spec"));
        if (!syntax) continue;
        th_type *filter = handler_filter_type(definition, wrapper, syntax, inner);
        ok = filter != nullptr;
        ir_annot_t *owner = p == 0 && n00bb_wrap_constructor(clause)
            ? ir_annot_get(&target->annots, N00BB_WRAP_OPERATION_TYPE_KEY) : nullptr;
        if (ok) *matches = th_match(filter, owner ? owner->t : actual->type);
    }
    if (ok && *matches && (clause->storage == N00BB_STORAGE_ALLOCATE || clause->storage == N00BB_STORAGE_RELEASE)) {
        th_type *inputs = handler_constructor_inputs(analysis, target);
        core_list_t(parse_tree_ptr_t) bindings = core_list_new(parse_tree_ptr_t);
        n00bb_collect_nodes(analysis->grammar, child_nt(analysis->grammar, clause->signature,
            CORE_STRING_STATIC("wrapper-key-bindings")), CORE_STRING_STATIC("pos-param"), &bindings);
        for (size_t b = 0; ok && *matches && b < bindings.len; b++) {
            core_string_t name = n00bb_parameter_name(bindings.data[b]);
            if (n00bb_parameter_named(target, name) >= 0) continue;
            th_type *input = inputs ? th_record_lookup(th_resolve(inputs), name) : nullptr;
            if (!input) { ok = n00bb_wrap_error(definition, bindings.data[b], false,
                CORE_STRING_STATIC("allocation input does not name a wrapper constructor input")); break; }
            parse_tree_t *syntax = child_nt(analysis->grammar, bindings.data[b], CORE_STRING_STATIC("type-spec"));
            th_type *filter = syntax ? handler_filter_type(definition, wrapper, syntax, inner) : input;
            ok = filter != nullptr;
            if (ok) *matches = th_match(filter, input);
        }
        core_list_free(bindings);
    }
    parse_tree_t *result = child_nt(analysis->grammar, clause->signature, CORE_STRING_STATIC("function-result"));
    parse_tree_t *types[] = {
        child_nt(analysis->grammar, child_nt(analysis->grammar, result, CORE_STRING_STATIC("return-type")), CORE_STRING_STATIC("union-tspec")),
        child_nt(analysis->grammar, child_nt(analysis->grammar, result, CORE_STRING_STATIC("error-type")), CORE_STRING_STATIC("one-tspec")),
    };
    th_type *actual[] = {th_func_ret(signature), th_func_error(signature)};
    for (size_t r = 0; ok && *matches && r < 2; r++) {
        if (!types[r]) continue;
        th_type *filter = handler_filter_type(definition, wrapper, types[r], inner);
        ok = filter != nullptr;
        if (ok) *matches = actual[r] && th_match(filter, actual[r]);
    }
    core_free(aliases);
    return ok;
}

static ir_func_t *
compile_handler(n00bb_link_analysis_t *analysis, ir_func_t *operation,
                 const n00bb_wrap_declaration_t *wrapper, const n00bb_wrap_clause_t *clause, bool request, ir_func_t *continuation)
{
    core_translation_unit_t *definition = unit_for_symbol(analysis->grammar, &analysis->units, wrapper->symbol);
    n00bb_tu_state_t *state = definition ? tu_state(definition) : nullptr;
    ir_annot_t *wrapped = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    ir_annot_t *implementation = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
    ir_func_t *target = implementation && implementation->v ? implementation->v->owner : nullptr;
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    uint32_t participant = n00bb_wrapper_participant(operation);
    bool call_clause = ir_annot_get(&operation->annots, N00BB_WRAP_CALL_TARGET_KEY) != nullptr;
    bool storage = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY) != nullptr;
    bool constructor = n00bb_wrap_constructor(clause);
    ir_annot_t *public_signature = ir_annot_get(&operation->annots, N00BB_WRAP_CALL_SIGNATURE_KEY);
    th_type *signature = target ? call_clause ? public_signature ? public_signature->t : target->type
        : n00bb_wrapper_inner_signature(analysis, operation) : nullptr;
    const th_arg *inner_argument = wrapped ? th_named_arg(th_resolve(wrapped->t), 0) : nullptr;
    if (!state || !wrapped || !signature || !th_is_closed(types, signature)) {
        if (definition) n00bb_wrap_error(definition, clause->node, true, CORE_STRING_STATIC("generic interception targets are not implemented yet"));
        return nullptr;
    }
    bool body_request = request && nt_is(analysis->grammar, parse_tree_parent(clause->guard), CORE_STRING_STATIC("context-manager"));
    if (request && !body_request && n00bb_wrap_mentions(clause->guard, CORE_STRING_STATIC("next"))) {
        n00bb_wrap_error(definition, clause->guard, false,
            CORE_STRING_STATIC("a resource request cannot depend on next or handler execution"));
        return nullptr;
    }
    core_buffer_t name = {0};
    ir_annot_t *storage_kind = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY);
    bool shared_storage = storage && !request && !clause->guard
        && (storage_kind->i.mag == N00BB_STORAGE_ALLOCATE || storage_kind->i.mag == N00BB_STORAGE_RELEASE)
        && !n00bb_wrap_mentions(clause->body, CORE_STRING_STATIC("site"))
        && !n00bb_wrap_mentions(clause->body, CORE_STRING_STATIC("next"));
    if (shared_storage)
        core_buffer_printf(&name, "$wrap_handler_%016llx_%016llx_%llu_%u",
            (unsigned long long)th_hash(types, wrapped->t), (unsigned long long)th_hash(types, signature),
            (unsigned long long)storage_kind->i.mag, clause->ordinal);
    else
        core_buffer_printf(&name, "$wrap_%s_%016llx_%.*s_%u_%016llx",
            request ? "request" : "handler", (unsigned long long)th_hash(types, wrapped->t), (int)operation->name.u8_bytes, operation->name.data,
            clause->ordinal, (unsigned long long)core_xxh3_64bits_raw(ir_module_name(operation->owner).data,
                ir_module_name(operation->owner).u8_bytes));
    ir_func_t *existing = ir_func_find(operation->owner, core_buffer_string(&name));
    if (existing) { core_buffer_release(&name); return existing; }
    th_type *reference = n00bb_reference_definition(types, wrapped->t);
    th_type *fields = reference ? th_type_definition(types, th_ind_referent(reference)) : nullptr;
    core_list_t(parse_tree_ptr_t) aliases = core_list_new(parse_tree_ptr_t);
    for (size_t p = 0; p < th_func_nparams(signature); p++) core_list_push(aliases, nullptr);
    bool matches = false;
    if (!n00bb_wrap_bindings(analysis->grammar, clause, target, signature, participant, aliases.data, &matches) || !matches) {
        core_list_free(aliases);
        return n00bb_wrap_error(definition, clause->node, false,
            CORE_STRING_STATIC("handler parameter pattern does not match the selected operation")), nullptr;
    }
    for (size_t p = 0; p < aliases.len; p++)
        if (aliases.data[p] && p != participant && !(constructor && p == 0) && core_string_eq(n00bb_parameter_name(aliases.data[p]), CORE_STRING_STATIC("self"))) {
            core_list_free(aliases);
            return n00bb_wrap_error(definition, clause->node, false,
                CORE_STRING_STATIC("the self alias must name the selected participant")), nullptr;
        }
    core_list_t(handler_parameter_t) parameters = core_list_new(handler_parameter_t);
    for (size_t f = 0; fields && f < th_record_len(th_resolve(fields)); f++) {
        const th_member *field = th_record_member(th_resolve(fields), f);
        if (core_string_eq(field->name, CORE_STRING_STATIC("__wrap_inner"))) continue;
        bool config = core_string_eq(field->name, CORE_STRING_STATIC("__wrap_config"));
        if (config || (storage && !constructor)) continue;
        core_string_t alias = field->name;
        if (!n00bb_wrap_mentions(request ? clause->guard : clause->body, alias)
            && !(constructor && !n00bb_wrap_zero_field(definition, field->type, 0))) continue;
        if (constructor && wrapper->config
            && n00bb_wrap_mentions(child_nt(analysis->grammar, clause->signature, CORE_STRING_STATIC("wrapper-key-bindings")), alias)) {
            core_buffer_t hidden = {0};
            core_buffer_printf(&hidden, "$wrap_field_%zu", f);
            alias = store_semantic_string(state, core_buffer_string(&hidden));
            core_buffer_release(&hidden);
        }
        core_list_push(parameters, ((handler_parameter_t){.name = alias, .type = field->type,
            .mode = constructor && !n00bb_wrap_zero_field(definition, field->type, 0) ? TH_OUT : TH_INOUT,
            .field = true, .argument = (int32_t)f}));
    }
    size_t field_count = parameters.len;
    if (wrapper->config && (constructor || clause->storage == N00BB_STORAGE_ALLOCATE || clause->storage == N00BB_STORAGE_RELEASE)) {
        th_type *inputs = th_record_lookup(th_resolve(fields), CORE_STRING_STATIC("__wrap_config"));
        for (size_t i = 0; inputs && i < th_record_len(th_resolve(inputs)); i++) {
            const th_member *input = th_record_member(th_resolve(inputs), i);
            if (!constructor && !n00bb_wrap_mentions(child_nt(analysis->grammar, clause->signature,
                    CORE_STRING_STATIC("wrapper-key-bindings")), input->name)) continue;
            core_list_push(parameters, ((handler_parameter_t){.name = input->name, .type = input->type,
                .mode = TH_IN, .config = true, .argument = (int32_t)i}));
        }
    }
    size_t argument_start = parameters.len;
    for (size_t p = 0; p < th_func_nparams(signature); p++) {
        core_buffer_t arg = {0};
        core_buffer_printf(&arg, "$wrap_arg_%zu", p);
        core_string_t alias = p == participant || (constructor && p == 0) ? CORE_STRING_STATIC("self")
            : aliases.data[p] ? n00bb_parameter_name(aliases.data[p]) : store_semantic_string(state, core_buffer_string(&arg));
        core_buffer_release(&arg);
        const th_param *parameter = th_func_param(signature, p);
        if (request && !body_request && (parameter->mode == TH_OUT || parameter->mode == TH_INOUT)
            && n00bb_wrap_mentions(clause->guard, alias)) {
            core_list_free(parameters);
            core_list_free(aliases);
            core_buffer_release(&name);
            n00bb_wrap_error(definition, clause->guard, true,
                CORE_STRING_STATIC("an automatic resource request cannot read an out or modify argument; use an explicit acquisition set"));
            return nullptr;
        }
        th_type *type = constructor && p == 0 ? wrapped->t : request && !body_request && th_mode_by_reference(parameter->mode)
            ? th_ind(types, 0, parameter->type) : parameter->type;
        core_list_push(parameters, ((handler_parameter_t){.name = alias, .type = type,
            .mode = request && !body_request ? TH_VIEW : body_request && parameter->mode == TH_OUT
                ? TH_INOUT : parameter->mode, .argument = (int32_t)p}));
    }
    if (call_clause) {
        if (!storage)
            core_list_push(parameters, ((handler_parameter_t){.name = CORE_STRING_STATIC("self"),
                .type = inner_argument->type, .mode = TH_IN, .self = true, .argument = -1}));
        for (uint32_t p = th_func_nparams(th_resolve(signature)); p < participant; p++) {
            core_buffer_t name = {0};
            core_buffer_printf(&name, "$wrap_capture_%u", p);
            core_list_push(parameters, ((handler_parameter_t){.name = ir_strdup(analysis->ir_context, core_buffer_string(&name)),
                .type = operation->params[p]->type, .mode = TH_IN, .capture = true, .argument = (int32_t)p}));
            core_buffer_release(&name);
        }
        if (!storage || n00bb_wrap_mentions(clause->body, CORE_STRING_STATIC("next")))
            core_list_push(parameters, ((handler_parameter_t){.name = CORE_STRING_STATIC("_$wrap_context"),
            .type = storage ? operation->params[participant]->type : wrapped->t,
            .mode = TH_IN, .context = true, .argument = -1}));
    }
    core_list_push(parameters, ((handler_parameter_t){.name = CORE_STRING_STATIC("$wrap_next_default"),
        .type = signature, .mode = TH_IN, .next = true, .argument = -1}));
    core_list_push(parameters, ((handler_parameter_t){.name = CORE_STRING_STATIC("next"),
        .type = signature, .mode = TH_IN, .next = true, .argument = -1}));
    core_buffer_t source = {0};
    core_buffer_printf(&source, "private func pending(");
    for (size_t p = 0; p < parameters.len; p++) {
        core_buffer_printf(&source, "%s%sp%zu: ", p ? ", " : "", handler_mode(parameters.data[p].mode), p);
        th_type *element = th_resolve(parameters.data[p].type);
        size_t rank = 0;
        while (th_kind_of(element) == TH_SEQUENCE) {
            core_buffer_puts(&source, "Array[");
            element = th_resolve(th_seq_elem(element));
            rank++;
        }
        core_buffer_puts(&source, "uint");
        for (size_t d = 0; d < rank; d++) core_buffer_putc(&source, ']');
    }
    core_buffer_printf(&source, request ? ") -> uint fail: uint { return pendingRequest() }\n" : ") -> uint fail: uint {}\n");
    parse_tree_t *root = n00bb_wrap_parse_tree(analysis->grammar, core_buffer_string(&source));
    core_buffer_release(&source);
    parse_tree_t *function = n00bb_find_node(analysis->grammar, root, CORE_STRING_STATIC("func-def"));
    parse_tree_t *body = function ? child_nt(analysis->grammar, function, CORE_STRING_STATIC("body")) : nullptr;
    parse_tree_t *copy = request ? body : parse_tree_clone(clause->body);
    bool ok = function && copy && handler_set_identifier(function, CORE_STRING_STATIC("pending"), core_buffer_string(&name));
    if (request) {
        parse_tree_t *returned = n00bb_find_node(analysis->grammar, body, CORE_STRING_STATIC("return-stmt"));
        parse_tree_t *expression = child_nt(analysis->grammar, returned, CORE_STRING_STATIC("expression"));
        parse_tree_t *recipe = parse_tree_clone(clause->guard);
        ok = ok && returned && expression && recipe;
        for (size_t i = 0; ok && i < core_tree_num_children(returned); i++)
            if (core_tree_child(returned, i) == expression) {
                ok = core_tree_set_child(returned, i, recipe);
                parse_tree_free(expression);
                break;
            }
    } else {
        ok = ok && handler_expand_next(analysis->grammar, copy, th_func_nparams(signature),
            th_func_error(signature) && !th_is_nil(th_resolve(th_func_error(signature))),
            !th_is_nil(th_resolve(th_func_ret(signature))), parameters.data + argument_start);
        for (size_t i = 0; ok && i < core_tree_num_children(function); i++)
            if (core_tree_child(function, i) == body) {
                ok = core_tree_set_child(function, i, copy);
                parse_tree_free(body);
                break;
            }
    }
    core_list_t(parse_tree_ptr_t) declarations = core_list_new(parse_tree_ptr_t);
    n00bb_collect_nodes(analysis->grammar, child_nt(analysis->grammar, function, CORE_STRING_STATIC("func-type-signature")), CORE_STRING_STATIC("pos-param"), &declarations);
    ok = ok && declarations.len == parameters.len;
    for (size_t p = 0; ok && p < declarations.len; p++) {
        core_buffer_t placeholder = {0};
        core_buffer_printf(&placeholder, "p%zu", p);
        ok = handler_set_identifier(declarations.data[p], core_buffer_string(&placeholder), parameters.data[p].name);
        core_buffer_release(&placeholder);
    }
    parse_tree_t *top = n00bb_find_node(analysis->grammar, root, CORE_STRING_STATIC("top-level-stmt"));
    ok = ok && n00bb_semantic_generated_declaration(definition, top, true);
    core_list_t(parse_sym_entry_ptr_t) symbols = core_list_new(parse_sym_entry_ptr_t);
    parse_tree_t *function_signature = child_nt(analysis->grammar, function, CORE_STRING_STATIC("func-type-signature"));
    for (size_t p = 0; p < declarations.len; p++) core_list_push(symbols, parse_tree_sym(declarations.data[p]));
    ok = ok && symbols.len == parameters.len;
    for (size_t p = 0; ok && p < declarations.len; p++) {
        if (!symbols.data[p]) { ok = false; break; }
        symbols.data[p]->type = parameters.data[p].type;
        int32_t argument = parameters.data[p].argument;
        const ir_shape_t *shape = !parameters.data[p].field && !parameters.data[p].config
            && argument >= 0 && (uint32_t)argument < target->n_params
            ? ir_value_shape(target->params[argument]) : nullptr;
        if (!handler_array_shape(state, symbols.data[p], parameters.data[p].type, shape)) {
            n00bb_wrap_error(definition, clause->node, true,
                CORE_STRING_STATIC("a wrapper handler cannot reconstruct a runtime flat-array parameter shape"));
            ok = false;
            break;
        }
        if (parameters.data[p].next) ok = parse_sym_set_binding(symbols.data[p], N00BB_WRAP_NEXT_KEY, symbols.data[p]);
        ok = handler_prime_type(state, child_nt(analysis->grammar, declarations.data[p], CORE_STRING_STATIC("type-spec")), parameters.data[p].type);
    }
    uint32_t receiver_parameter = constructor ? 0 : participant;
    if (ok && (!call_clause || constructor) && aliases.data[receiver_parameter]
        && !core_string_eq(n00bb_parameter_name(aliases.data[receiver_parameter]), CORE_STRING_STATIC("self")))
        ok = handler_alias(definition, function, n00bb_parameter_name(aliases.data[receiver_parameter]), symbols.data[argument_start + receiver_parameter]);
    parse_sym_entry_t *descriptor = ok ? symbols.data[parameters.len - 2] : nullptr;
    if (ok && clause->descriptor.data) ok = handler_alias(definition, function, clause->descriptor, descriptor);
    th_type *self_type = !call_clause ? th_func_param(signature, participant)->type
        : constructor ? wrapped->t : !storage ? inner_argument->type : nullptr;
    parse_sym_entry_t *self = self_type ? symbols.data[argument_start + (!call_clause ? participant : 0)] : nullptr;
    if (call_clause && !storage)
        for (size_t p = 0; p < parameters.len; p++) if (parameters.data[p].self) self = symbols.data[p];
    if (self_type) ok = ok && handler_internal_self(analysis, definition, operation, copy, constructor,
        self_type, self, constructor ? th_func_param(signature, 0)->type : nullptr, nullptr, parameters.data, field_count, fields);
    parse_tree_t *result = child_nt(analysis->grammar, function_signature, CORE_STRING_STATIC("function-result"));
    ok = ok && handler_prime_type(state, child_nt(analysis->grammar,
        child_nt(analysis->grammar, result, CORE_STRING_STATIC("return-type")), CORE_STRING_STATIC("union-tspec")), request ? th_var(types) : th_func_ret(signature))
        && handler_prime_type(state, child_nt(analysis->grammar,
            child_nt(analysis->grammar, result, CORE_STRING_STATIC("error-type")), CORE_STRING_STATIC("one-tspec")),
            body_request ? th_var(types) : request ? th_nil(types) : th_func_error(signature) ? th_func_error(signature) : th_nil(types))
        && n00bb_wrap_bind_inner(definition, parse_tree_sym(function), call_clause ? inner_argument->type : th_func_param(signature, participant)->type)
        && n00bb_semantic_generated_body(definition, top)
        && handler_expand_descriptor(analysis->grammar, definition, clause, copy, target->n_params,
            descriptor, symbols.data + argument_start, call_clause ? operation : target, argument_start)
        && n00bb_classify_calls(analysis->grammar, &definition, 1);
    for (size_t p = 0; ok && p < parameters.len; p++)
        if (!parameters.data[p].field
            && parameters.data[p].argument >= 0 && parameters.data[p].mode == TH_IN
            && (clause->descriptor.data || handler_rebinds(analysis->grammar, copy, parameters.data[p].name)
                || ((size_t)parameters.data[p].argument < aliases.len && aliases.data[parameters.data[p].argument]
                    && handler_rebinds(analysis->grammar, copy, n00bb_parameter_name(aliases.data[parameters.data[p].argument])))))
            symbols.data[p]->mutability = PARSE_SYM_MUTABLE;
    if (ok && storage) ok = handler_storage_environment(analysis->grammar, definition, copy,
        parse_symtab_scope_for_node(state->annotations->symtab, function), wrapper->symbol->member_scope);
    ir_func_t *helper = ok ? ir_func_add(operation->owner, core_buffer_string(&name), parse_tree_sym(function)->type, IR_LINK_INTERNAL) : nullptr;
    core_buffer_release(&name);
    ok = helper && (!constructor || ir_annot_set_bool(analysis->ir_context, &helper->annots, N00BB_WRAPPED_CONSTRUCTOR_KEY, true))
        && ir_func_set_callable_contract(helper, helper->type)
        && ir_annot_set(analysis->ir_context, &helper->annots,
            (ir_annot_t){.key = N00BB_WRAP_HANDLER_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = wrapped->t})
        && ir_annot_set(analysis->ir_context, &helper->annots,
            (ir_annot_t){.key = N00BB_WRAP_DEFINITION_KEY, .kind = IR_ANNOT_STR, .s = definition->module.identifier})
        && n00bb_lower_generated_body(analysis, definition, parse_tree_sym(function), helper);
    for (size_t p = 0; ok && p < parameters.len; p++) {
        handler_parameter_t parameter = parameters.data[p];
        ir_value_t *value = helper->params[p];
        if (parameter.field) ok = ir_annot_set(analysis->ir_context, &value->annots,
            (ir_annot_t){.key = HANDLER_FIELD, .kind = IR_ANNOT_STR,
                .s = th_record_member(th_resolve(fields), parameter.argument)->name});
        else if (parameter.config) ok = parameter.argument < 0
            ? ir_annot_set_bool(analysis->ir_context, &value->annots, HANDLER_CONFIG, true)
            : ir_annot_set(analysis->ir_context, &value->annots,
                (ir_annot_t){.key = HANDLER_CONFIG, .kind = IR_ANNOT_STR, .s = parameter.name});
        else if (parameter.self) ok = ir_annot_set_bool(analysis->ir_context, &value->annots, N00BB_WRAP_CALL_SELF_KEY, true);
        else if (parameter.capture) ok = ir_annot_set(analysis->ir_context, &value->annots,
            (ir_annot_t){.key = N00BB_WRAP_CALL_CAPTURE_KEY, .kind = IR_ANNOT_INT, .i = {.mag = parameter.argument}});
        else if (parameter.context) ok = ir_annot_set_bool(analysis->ir_context, &value->annots, N00BB_WRAP_CALL_CONTEXT_KEY, true);
        else if (parameter.next) ok = ir_annot_set_bool(analysis->ir_context, &value->annots, HANDLER_NEXT,
            core_string_eq(parameter.name, CORE_STRING_STATIC("next")));
        else ok = ir_annot_set(analysis->ir_context, &value->annots,
            (ir_annot_t){.key = HANDLER_ARGUMENT, .kind = IR_ANNOT_INT, .i = {.mag = parameter.argument}});
    }
    if (ok && storage) ok = ir_annot_set(analysis->ir_context, &helper->annots,
        (ir_annot_t){.key = N00BB_WRAP_STORAGE_KIND_KEY, .kind = IR_ANNOT_INT, .i = {.mag = clause->storage}});
    ok = ok && handler_bind_next(definition, helper, target, !request && clause->storage == N00BB_STORAGE_INITIALIZE && !constructor);
    if (clause->storage == N00BB_STORAGE_INITIALIZE)
        ok = ok && handler_continuation(analysis, helper, continuation);
    if (root) core_list_push(state->restored_wrapper_templates, root);
    core_list_free(parameters);
    core_list_free(aliases);
    core_list_free(declarations);
    core_list_free(symbols);
    if (!ok) return nullptr;
    parse_tree_sym(function)->is_synthetic = true;
    parse_scope_t *helper_scope = parse_symtab_scope_for_node(state->annotations->symtab, function);
    for (parse_scope_t *scope = state->annotations->symtab->all_scopes; scope; scope = scope->all_next) {
        bool inside = false;
        for (parse_scope_t *at = scope; at; at = at->parent) if (at == helper_scope) inside = true;
        if (inside)
            for (parse_sym_entry_t *symbol = scope->first_in_scope; symbol; symbol = symbol->next_in_scope)
                symbol->is_synthetic = true;
    }
    n00bb_typing_t typing = {0};
    ok = n00bb_infer_function(analysis, helper, &typing);
    ok = ok && n00bb_rewrite_function(analysis, helper, &typing);
    for (uint32_t b = 0; ok && b < helper->n_blocks; b++)
        for (uint32_t i = 0; ok && i < helper->blocks[b]->n_instrs; i++) {
            ir_instr_t *call = helper->blocks[b]->instrs[i];
            if (call->op == IR_OP_CALL) ok = n00bb_wrap_argument_specialization(n00bb_direct_call_target(call), call);
        }
    n00bb_typing_free(&typing);
    ok = ok && n00bb_specialize_wrapper_helpers(analysis, helper);
    return ok ? helper : nullptr;
}

static ir_func_t *
handler_with_resources(n00bb_link_analysis_t *analysis, ir_func_t *operation,
                        const n00bb_wrap_declaration_t *wrapper, const n00bb_wrap_clause_t *clause,
                        ir_func_t *continuation)
{
    n00bb_wrap_clause_t selected = *clause;
    ir_func_t *recipe = nullptr;
    parse_tree_t *scope = clause->guard ? nullptr : n00bb_wrap_body_with(analysis->grammar, clause->body);
    core_list_t(parse_tree_ptr_t) managers = core_list_new(parse_tree_ptr_t);
    for (size_t c = 0; scope && c < core_tree_num_children(scope); c++) {
        parse_tree_t *child = core_tree_child(scope, c);
        if (nt_is(analysis->grammar, child, CORE_STRING_STATIC("context-manager"))) core_list_push(managers, child);
        else if (parse_tree_is_group(child))
            n00bb_collect_nodes(analysis->grammar, child, CORE_STRING_STATIC("context-manager"), &managers);
    }
    if (managers.len == 1 && core_tree_num_children(managers.data[0]) == 1) {
        selected.guard = child_nt(analysis->grammar, managers.data[0], CORE_STRING_STATIC("expression"));
        selected.body = child_nt(analysis->grammar, scope, CORE_STRING_STATIC("body"));
        recipe = compile_handler(analysis, operation, wrapper, &selected, true, nullptr);
        if (!recipe) { core_list_free(managers); return nullptr; }
        if (!th_env_implements(ir_ctx_types(analysis->ir_context), th_resolve(th_func_ret(recipe->type)),
                CORE_STRING_STATIC("sys.internal.guard_protocol.Resource_Request"))) {
            selected = *clause;
            recipe = nullptr;
        }
    }
    core_list_free(managers);
    core_translation_unit_t *definition = unit_for_symbol(analysis->grammar, &analysis->units, wrapper->symbol);
    if (selected.guard) {
        if (!recipe) recipe = compile_handler(analysis, operation, wrapper, &selected, true, nullptr);
        if (!recipe || !n00bb_validate_resource_recipe(analysis, definition, &selected, recipe, operation)
            || !ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_RESOURCE_KEY, .kind = IR_ANNOT_VALUE,
                    .v = ir_func_address(recipe->owner, recipe)})) return nullptr;
    }
    return compile_handler(analysis, operation, wrapper, &selected, false, continuation);
}

ir_func_t *
n00bb_wrap_shadow_requirement(n00bb_link_analysis_t *analysis, ir_func_t *implementation)
{
    core_buffer_t name = {0}, qualified = {0}, target = {0};
    core_buffer_printf(&name, "__n00bb_shadow_%016llx", (unsigned long long)ir_func_identity(implementation));
    ir_func_t *requirement = ir_func_find(implementation->owner, core_buffer_string(&name));
    if (requirement) { core_buffer_release(&name); return requirement; }
    core_string_t module = ir_module_name(implementation->owner);
    core_buffer_printf(&qualified, "%.*s.%.*s", (int)module.u8_bytes, module.data,
        (int)name.byte_len, name.data);
    core_buffer_printf(&target, "%.*s.%.*s", (int)module.u8_bytes, module.data,
        (int)implementation->name.u8_bytes, implementation->name.data);
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    size_t count = th_func_nparams(implementation->type);
    th_param *parameters = core_alloc_array(th_param, count);
    for (size_t p = 0; p < count; p++) parameters[p] = *th_func_param(implementation->type, p);
    th_type *receiver = count ? parameters[0].type : nullptr;
    if (count) parameters[0].type = th_var(types);
    th_type *contract = count ? th_func_with_error(types, th_func_ret(implementation->type),
        th_func_error(implementation->type), parameters, count, nullptr, nullptr, 0) : nullptr;
    th_member method = {.name = CORE_STRING_STATIC("invoke"), .type = contract};
    th_type *trait = contract ? th_trait(types, core_buffer_string(&qualified), &method, 1, nullptr, 0) : nullptr;
    th_env *environment = th_env_new_in_context(types);
    th_ctx *probe = th_ctx_new();
    th_env_method_t chosen = {0};
    bool ok = trait && th_env_register_trait_contracts(environment, core_buffer_string(&qualified),
        module, CORE_STRING_STATIC("default"), TH_ENV_PUBLIC, trait)
        && th_env_register_function_contract(environment, core_buffer_string(&target), CORE_STRING_STATIC("invoke"),
            module, CORE_STRING_STATIC("default"), TH_ENV_PUBLIC, implementation->type)
        && th_env_freeze(environment)
        && th_ctx_set_environment(probe, environment, module, CORE_STRING_STATIC("default"))
        && th_env_method_resolve(probe, receiver, core_buffer_string(&qualified), CORE_STRING_STATIC("invoke"), &chosen)
            == TH_ENV_METHOD_FOUND
        && core_string_eq(chosen.qualified_name, core_buffer_string(&target));
    th_ctx_free(probe);
    th_env_free(environment);
    core_free(parameters);
    requirement = ok ? ir_func_add(implementation->owner, core_buffer_string(&name), implementation->type, IR_LINK_EXTERNAL) : nullptr;
    ok = requirement && ir_func_set_callable_contract(requirement, implementation->type)
        && ir_annot_set(analysis->ir_context, &requirement->annots,
            (ir_annot_t){.key = N00BB_WRAP_SHADOW_TRAIT_KEY, .kind = IR_ANNOT_TYPE, .t = trait})
        && ir_annot_set(analysis->ir_context, &requirement->annots,
            (ir_annot_t){.key = N00BB_WRAP_SHADOW_IMPL_KEY, .kind = IR_ANNOT_VALUE,
                .v = ir_func_address(implementation->owner, implementation)});
    core_buffer_release(&name);
    core_buffer_release(&qualified);
    core_buffer_release(&target);
    return ok ? requirement : nullptr;
}

ir_func_t *
n00bb_wrap_shadow_implementation(n00bb_link_analysis_t *analysis, th_type *receiver,
                                 core_string_t trait, core_string_t method)
{
    if (!core_string_starts_with(n00bb_name_leaf(trait), CORE_STRING_STATIC("__n00bb_shadow_"))
        || !core_string_eq(method, CORE_STRING_STATIC("invoke"))) return nullptr;
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        core_string_t member = {0};
        if (!n00bb_name_member(trait, unit->module.identifier, &member)) continue;
        ir_module_t *modules[] = {tu_state(unit)->ir_module,
            interface_body_module(analysis, unit->module.identifier)};
        for (size_t m = 0; m < sizeof(modules) / sizeof(*modules); m++) {
            ir_func_t *requirement = modules[m] ? ir_func_find(modules[m], member) : nullptr;
            ir_annot_t *implementation = requirement ? ir_annot_get(&requirement->annots, N00BB_WRAP_SHADOW_IMPL_KEY) : nullptr;
            ir_func_t *target = implementation && implementation->v ? n00bb_cached_body(implementation->v->owner) : nullptr;
            const th_param *self = target && th_func_nparams(target->type) ? th_func_param(target->type, 0) : nullptr;
            if (self && (th_same_type(self->type, receiver)
                    || (th_mode_by_reference(self->mode) && th_same_type(self->type, th_ind_referent(th_resolve(receiver))))))
                return target;
        }
    }
    return nullptr;
}

static ir_instr_t *
shadow_call(n00bb_link_analysis_t *analysis, ir_lower_context_t *context,
            ir_func_t *implementation, ir_value_t **arguments, size_t count, ir_span_t span)
{
    ir_func_t *requirement = n00bb_wrap_shadow_requirement(analysis, implementation);
    ir_annot_t *trait = requirement ? ir_annot_get(&requirement->annots, N00BB_WRAP_SHADOW_TRAIT_KEY) : nullptr;
    core_string_t name = {0};
    ir_instr_t *selection = trait && count && th_trait_name(trait->t, &name)
        ? ir_lower_emit_instruction(context, IR_OP_TRAIT_METHOD, span) : nullptr;
    bool ok = selection && ir_lower_set_temp_dest(context, selection, CORE_STRING_STATIC("__wrap_shadow_"), implementation->type)
        && ir_instr_operand_name(selection, name) && ir_instr_operand_name(selection, CORE_STRING_STATIC("invoke"))
        && ir_instr_operand_value(selection, arguments[0])
        && ir_instr_operand_value(selection, ir_func_address(requirement->owner, requirement));
    ir_instr_t *call = ok ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    ok = call && ir_lower_set_temp_dest(context, call, CORE_STRING_STATIC("__wrap_handled_"),
            ir_call_outcome_type(context->module, implementation->type))
        && ir_instr_operand_value(call, selection->dest) && ir_instr_set_call_signature(call, implementation->type);
    for (size_t p = 0; ok && p < count; p++) ok = ir_instr_operand_value(call, arguments[p]);
    ok = ok && ir_annot_set(analysis->ir_context, &context->function->annots,
        (ir_annot_t){.key = N00BB_WRAP_SHADOW_TRAIT_KEY, .kind = IR_ANNOT_TYPE, .t = trait->t});
    return ok ? call : nullptr;
}

static bool
emit_handler(n00bb_link_analysis_t *analysis, ir_func_t *operation, ir_func_t *helper)
{
    ir_annot_t *wrapped = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    const th_arg *inner_type = wrapped ? th_named_arg(th_resolve(wrapped->t), 0) : nullptr;
    core_translation_unit_t *unit = unit_for_ir_module(analysis, operation->owner);
    if (!inner_type || !ir_func_discard_body(operation)) return false;
    operation->linkage = IR_LINK_INTERNAL;
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t context = n00bb_wrapper_body(analysis, unit, operation, lower);
    ir_span_t span = operation->span;
    span.implied = true;
    uint32_t participant = n00bb_wrapper_participant(operation);
    ir_value_t *object = operation->params[participant];
    bool storage_operation = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY) != nullptr;
    if (!storage_operation && !n00bb_wrapper_check_active(&context, object, span)) {
        core_free(lower);
        return false;
    }
    ir_value_t *place = storage_operation ? nullptr
        : n00bb_field_storage(&context, object, CORE_STRING_STATIC("__wrap_inner"), inner_type->type, span);
    ir_value_t *inner = place ? n00bb_emit_indirect_read(&context, place, inner_type->type, span) : nullptr;
    core_list_t(n00bb_ir_value_ptr_t) arguments = core_list_new(n00bb_ir_value_ptr_t);
    th_type *signature = th_resolve(helper->type);
    core_list_t(n00bb_ir_value_ptr_t) normalized = core_list_new(n00bb_ir_value_ptr_t);
    bool ok = true;
    if (storage_operation) {
        for (uint32_t p = 0; p < participant; p++) core_list_push(normalized, operation->params[p]);
    } else ok = inner != nullptr
        && n00bb_normalize_wrapper_arguments(analysis, &context, operation, inner, &normalized);
    ir_value_t *receiver = nullptr;
    ir_annot_t *storage_kind = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY);
    if (storage_kind && storage_kind->i.mag == N00BB_STORAGE_INITIALIZE
        && n00bb_wrap_declaration(n00bb_nominal_symbol(analysis,
            th_func_param(th_resolve(operation->type), 0)->type, nullptr))) receiver = normalized.data[0];
    for (uint32_t p = 0; ok && p < helper->n_params; p++) {
        ir_value_t *formal = helper->params[p];
        ir_annot_t *field = ir_annot_get(&formal->annots, HANDLER_FIELD);
        ir_annot_t *argument = ir_annot_get(&formal->annots, HANDLER_ARGUMENT);
        ir_value_t *value = nullptr;
        th_type *type = th_func_param(signature, p)->type;
        if (field) value = n00bb_field_storage(&context, receiver ? receiver : object, field->s, type, span);
        else if (ir_annot_get(&formal->annots, N00BB_WRAP_CALL_SELF_KEY)) value = inner;
        else if (ir_annot_get(&formal->annots, N00BB_WRAP_CALL_CONTEXT_KEY)) value = object;
        else if (ir_annot_get(&formal->annots, N00BB_WRAP_CALL_CAPTURE_KEY))
            value = operation->params[ir_annot_get(&formal->annots, N00BB_WRAP_CALL_CAPTURE_KEY)->i.mag];
        else if (ir_annot_get(&formal->annots, HANDLER_CONFIG)) {
            if (storage_operation) {
                ir_annot_t *layer = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_LAYER_KEY);
                value = object;
                for (uint64_t i = 0; value && layer && i < layer->i.mag; i++)
                    value = n00bb_storage_extract(&context, value, CORE_STRING_STATIC("outer"), span);
                value = value ? n00bb_storage_extract(&context, value, CORE_STRING_STATIC("config"), span) : nullptr;
            } else {
                ir_value_t *storage = n00bb_field_storage(&context, object, CORE_STRING_STATIC("__wrap_config"), type, span);
                value = storage ? n00bb_emit_indirect_read(&context, storage, type, span) : nullptr;
            }
            ir_annot_t *input = ir_annot_get(&formal->annots, HANDLER_CONFIG);
            if (value && input->kind == IR_ANNOT_STR) value = n00bb_storage_extract(&context, value, input->s, span);
        } else if (argument) value = receiver && argument->i.mag == 0
            ? n00bb_wrapper_receiver(&context, receiver, type, span) : normalized.data[argument->i.mag];
        else {
            ir_instr_t *unused = ir_lower_emit_instruction(&context, IR_OP_UNDEF, span);
            if (unused && ir_lower_set_temp_dest(&context, unused, CORE_STRING_STATIC("__wrap_next_"), type)) value = unused->dest;
        }
        ok = value != nullptr;
        core_list_push(arguments, value);
    }
    ir_instr_t *call = ok && storage_operation
        ? shadow_call(analysis, &context, helper, arguments.data, arguments.len, span)
        : ok ? ir_lower_emit_instruction(&context, IR_OP_CALL, span) : nullptr;
    if (storage_operation) ok = call != nullptr;
    else {
        ok = call && ir_lower_set_temp_dest(&context, call, CORE_STRING_STATIC("__wrap_handled_"), ir_call_outcome_type(context.module, signature))
            && ir_instr_operand_value(call, ir_func_address(helper->owner, helper)) && ir_instr_set_call_signature(call, signature);
        for (size_t p = 0; ok && p < arguments.len; p++) ok = ir_instr_operand_value(call, arguments.data[p]);
    }
    for (uint32_t p = 0; ok && p < helper->n_params; p++) {
        ir_annot_t *argument = ir_annot_get(&helper->params[p]->annots, HANDLER_ARGUMENT);
        ir_annot_t *kind = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY);
        uint32_t protected = kind && (kind->i.mag == N00BB_STORAGE_INITIALIZE || kind->i.mag == N00BB_STORAGE_FINALIZE)
            ? 0 : participant;
        if (!argument || argument->i.mag != protected) continue;
        ok = ir_annot_set_bool(analysis->ir_context, &call->annots, N00BB_WRAP_OPERATION_GUARD_KEY, true)
            && ir_annot_set(analysis->ir_context, &call->annots,
                (ir_annot_t){.key = N00BB_WRAPPED_CONSTRUCTOR_KEY, .kind = IR_ANNOT_INT, .i = {.mag = p}});
    }
    ir_value_t *result = ok ? call->dest : nullptr;
    result = n00bb_wrapper_forward_result(&context, result, signature, span);
    ok = result != nullptr;
    ir_instr_t *ret = ok ? ir_instr_add(context.block, IR_OP_RETURN) : nullptr;
    ok = ret && ir_instr_operand_value(ret, result)
        && ir_annot_set_bool(analysis->ir_context, &operation->annots, HANDLER_WOVEN, true);
    core_list_free(arguments);
    core_list_free(normalized);
    core_free(lower);
    return ok && (!storage_operation || n00bb_specialize_wrapper_helpers(analysis, operation));
}

static size_t
handler_depth(ir_func_t *operation)
{
    size_t depth = 0;
    for (ir_func_t *layer = operation; layer && depth < 64;) {
        ir_annot_t *target = ir_annot_get(&layer->annots, N00BB_WRAP_BOUND_TARGET_KEY);
        if (!target) target = ir_annot_get(&layer->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        if (!target || !target->v) break;
        depth++;
        layer = target->v->owner;
    }
    return depth;
}

static int
handler_order(const void *left, const void *right)
{
    size_t a = handler_depth(*(ir_func_t *const *)left), b = handler_depth(*(ir_func_t *const *)right);
    return a < b ? -1 : a > b;
}

static void
handler_evidence_tokens(core_buffer_t *text, parse_tree_t *node)
{
    if (!node) return;
    if (core_tree_is_leaf(node)) {
        core_buffer_append_string(text, parse_tree_leaf_text(node));
        core_buffer_putc(text, ' ');
        return;
    }
    for (size_t c = 0; c < core_tree_num_children(node); c++)
        handler_evidence_tokens(text, core_tree_child(node, c));
}

static void
handler_evidence_clause(core_buffer_t *text, const n00bb_wrap_clause_t *clause, const char *reason)
{
    core_buffer_printf(text, "    clause %u%s: %s", clause->ordinal + 1, clause->required ? " required" : "", reason);
    if (clause->predicate) {
        core_buffer_printf(text, "; ");
        handler_evidence_tokens(text, clause->predicate);
    }
    core_buffer_putc(text, '\n');
}

static size_t
handler_operation_count(n00bb_link_analysis_t *analysis)
{
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_wrapper_bodies(analysis, &functions);
    size_t count = 0;
    for (size_t f = 0; f < functions.len; f++)
        count += ir_annot_get(&functions.data[f]->annots, N00BB_WRAP_OPERATION_TYPE_KEY) != nullptr
            && !ir_annot_get(&functions.data[f]->annots, N00BB_WRAP_CALL_TARGET_KEY);
    core_list_free(functions);
    return count;
}

static bool
weave_function_wrappers(n00bb_link_analysis_t *analysis, bool *expanded, ir_summaries_t **previous)
{
    size_t inventory = handler_operation_count(analysis);
    core_list_t(n00bb_ir_func_ptr_t) operations = core_list_new(n00bb_ir_func_ptr_t);
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_wrapper_bodies(analysis, &functions);
    for (size_t f = 0; f < functions.len; f++) {
        ir_func_t *function = functions.data[f];
        if (ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
            && !ir_annot_bool(&function->annots, HANDLER_WOVEN)
            && !ir_annot_bool(&function->annots, N00BB_WRAP_CALLS_WOVEN_KEY)
            && th_is_closed(ir_module_types(function->owner), function->type)) {
            if (!n00bb_validate_operation_requirements(analysis, function)
                || !n00bb_specialize_wrapper_helpers(analysis, function)) {
                core_list_free(functions);
                core_list_free(operations);
                return false;
            }
            core_list_push(operations, function);
        }
    }
    core_list_free(functions);
    qsort(operations.data, operations.len, sizeof(*operations.data), handler_order);
    bool ok = true;
    size_t stage = SIZE_MAX;
    ir_summaries_t *summaries = *previous;
    for (size_t o = 0; ok && o < operations.len; o++) {
        ir_func_t *operation = operations.data[o];
        ir_annot_t *type = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
        parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, type->t, nullptr);
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
        if (!wrapper || !wrapper->clause_count) continue;
        if (handler_depth(operation) != stage) {
            ir_summaries_t *next = n00bb_wrapper_stage_summaries(analysis, summaries, nullptr);
            ir_summaries_free(summaries);
            summaries = next;
            stage = handler_depth(operation);
            if (!summaries) { ok = false; break; }
        }
        ir_annot_t *target = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        ir_func_t *base = target && target->v ? target->v->owner : nullptr;
        for (ir_annot_t *inner = base ? ir_annot_get(&base->annots, N00BB_WRAP_OPERATION_TARGET_KEY) : nullptr;
             inner && inner->v; inner = ir_annot_get(&base->annots, N00BB_WRAP_OPERATION_TARGET_KEY)) base = inner->v->owner;
        const n00bb_wrap_clause_t *selected = nullptr;
        core_buffer_t evidence = {0};
        ir_annot_t *bound = ir_annot_get(&operation->annots, N00BB_WRAP_BOUND_TARGET_KEY);
        ir_func_t *inner_operation = bound && bound->v ? bound->v->owner
            : target && target->v ? target->v->owner : nullptr;
        inner_operation = inner_operation ? n00bb_cached_body(inner_operation) : nullptr;
        ir_summary_t *inner_summary = inner_operation ? ir_summary_for(summaries, inner_operation) : nullptr;
        uint32_t participant = n00bb_wrapper_participant(operation);
        uint8_t inner_role = inner_operation ? n00bb_parameter_role(inner_operation, inner_summary, participant) : 0;
        uint64_t inner_effects = inner_summary ? ir_summary_effect_bits(inner_summary) : 0;
        for (uint32_t p = 0; inner_operation && p < inner_operation->n_params; p++) {
            core_string_t parameter = inner_operation->params[p]->name;
            uint8_t role = n00bb_parameter_role(inner_operation, inner_summary, p);
            core_buffer_printf(&evidence, "    inner parameter %u %.*s: reads=%s writes=%s lends=%s\n", p,
                (int)parameter.u8_bytes, parameter.data, role & N00BB_ROLE_READS ? "true" : "false",
                role & N00BB_ROLE_WRITES ? "true" : "false", role & N00BB_ROLE_LENDS ? "true" : "false");
        }
        core_translation_unit_t *definition = unit_for_symbol(analysis->grammar, &analysis->units, symbol);
        for (size_t c = 0; ok && c < wrapper->clause_count; c++) {
            const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
            if (clause->attachment != N00BB_WRAP_FUNCTION || clause->storage != N00BB_STORAGE_NONE) continue;
            parse_tree_t *name = child_nt(analysis->grammar, clause->target, CORE_STRING_STATIC("dotted-name"));
            if (clause->target) {
                bool named = false;
                if (!n00bb_wrapper_named_target(analysis, definition, name, base, &named)) {
                    ok = false;
                    break;
                }
                if (!named) {
                    handler_evidence_clause(&evidence, clause, "excluded: different operation symbol");
                    continue;
                }
            }
            if (clause->participant.data && n00bb_parameter_named(base, clause->participant) != participant) {
                handler_evidence_clause(&evidence, clause, "excluded: different participant");
                continue;
            }
            ir_annot_t *target_annotation = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
            ir_func_t *inner = bound && bound->v ? bound->v->owner
                : target_annotation && target_annotation->v ? target_annotation->v->owner : nullptr;
            inner = inner ? n00bb_cached_body(inner) : nullptr;
            bool matches = false;
            th_type *inner_signature = n00bb_wrapper_inner_signature(analysis, operation);
            if (!inner || !inner_signature || !handler_signature_matches(analysis, definition, wrapper, clause, base, inner_signature, participant, nullptr, &matches)) {
                ok = false;
                break;
            }
            if (!matches) {
                handler_evidence_clause(&evidence, clause, "excluded: signature/mode/result filter");
                continue;
            }
            if (!n00bb_wrapper_predicate(analysis, definition, clause, clause->predicate, inner, participant, summaries, nullptr, &matches)) {
                ok = false;
                break;
            }
            if (!matches) {
                handler_evidence_clause(&evidence, clause, "excluded: predicate is false");
                continue;
            }
            if (selected) {
                ok = n00bb_wrap_error(definition, clause->node, false,
                    CORE_STRING_STATIC("multiple wrapper clauses match this operation; clause order does not choose one"));
                break;
            }
            selected = clause;
            handler_evidence_clause(&evidence, clause, "selected");
        }
        if (ok) ok = ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_EVIDENCE_KEY, .kind = IR_ANNOT_STR,
                    .s = ir_strdup(analysis->ir_context, core_buffer_string(&evidence))})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_INNER_ROLE_KEY, .kind = IR_ANNOT_INT, .i = {.mag = inner_role}})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_INNER_EFFECTS_KEY, .kind = IR_ANNOT_INT, .i = {.mag = inner_effects}});
        core_buffer_release(&evidence);
        if (ok && selected) {
            ir_func_t *helper = handler_with_resources(analysis, operation, wrapper, selected, nullptr);
            ok = helper && emit_handler(analysis, operation, helper)
                && ir_annot_set(analysis->ir_context, &operation->annots,
                    (ir_annot_t){.key = N00BB_WRAP_SELECTED_CLAUSE_KEY, .kind = IR_ANNOT_INT, .i = {.mag = selected->ordinal}});
            if (ok) ok = n00bb_weave_internal_calls(analysis, operation, wrapper, summaries)
                && n00bb_coordinate_wrapper_resources(analysis, operation)
                && (analysis->defer_program_analysis
                    || n00bb_specialize_wrapper_helpers(analysis, operation));
            if (ok && handler_operation_count(analysis) != inventory) {
                *expanded = true;
                break;
            }
        } else if (ok) {
            ok = n00bb_weave_internal_calls(analysis, operation, wrapper, summaries)
                && n00bb_coordinate_wrapper_resources(analysis, operation)
                && (analysis->defer_program_analysis
                    || n00bb_specialize_wrapper_helpers(analysis, operation));
        }
    }
    *previous = summaries;
    core_list_free(operations);
    return ok;
}

static bool
weave_function_wrapper_stages(n00bb_link_analysis_t *analysis, ir_summaries_t **previous)
{
    if (!analysis->has_wrappers) return true;
    core_list_t(n00bb_ir_func_ptr_t) helpers = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_wrapper_bodies(analysis, &helpers);
    bool bound = true;
    for (size_t f = 0; bound && f < helpers.len; f++) {
        ir_func_t *function = helpers.data[f];
        if (ir_annot_bool(&function->annots, N00BB_WRAP_ARGUMENTS_FUNCTION_KEY)
            || ir_annot_get(&function->annots, N00BB_WRAP_HANDLER_TYPE_KEY))
            bound = n00bb_specialize_wrapper_helpers(analysis, function);
    }
    core_list_free(helpers);
    if (!bound) return false;
    for (size_t pass = 0; ; pass++) {
        if (n00bb_setting_bool(N00BB_KEY_DEV_PROFILE_COMPILE))
            fprintf(stderr, "PROFILE wrapper-weave-pass %zu units=%zu\n", pass, analysis->units.len);
        bool expanded = false;
        if (!n00bb_weave_storage(analysis)
            || !n00bb_generate_wrapper_adapters(analysis)
            || !weave_function_wrappers(analysis, &expanded, previous)) return false;
        if (!expanded) return n00bb_weave_scoped_calls(analysis, *previous);
        if (pass >= 63) {
            for (size_t u = 0; u < analysis->units.len; u++) {
                core_translation_unit_t *unit = analysis->units.data[u];
                ir_module_t *module = unit_module(tu_state(unit));
                for (size_t f = 0; module && f < ir_func_count(module); f++) {
                    ir_func_t *function = ir_func_at(module, f);
                    ir_annot_t *type = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
                    parse_sym_entry_t *symbol = type ? n00bb_nominal_symbol(analysis, type->t, nullptr) : nullptr;
                    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
                    if (wrapper) return n00bb_wrap_error(unit, wrapper->declaration, true,
                        CORE_STRING_STATIC("wrapper handler expansion exceeds 64 discovery passes"));
                }
            }
            return false;
        }
        core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
        n00bb_wrapper_bodies(analysis, &functions);
        bool reset = true;
        for (size_t f = 0; reset && f < functions.len; f++) {
            ir_func_t *function = functions.data[f];
            if (!ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
                || ir_annot_get(&function->annots, N00BB_WRAP_CALL_TARGET_KEY)
                || interface_body_module(analysis, ir_module_name(function->owner)) == function->owner) continue;
            reset = ir_func_discard_body(function)
                && ir_annot_set_bool(analysis->ir_context, &function->annots, HANDLER_WOVEN, false)
                && ir_annot_set_bool(analysis->ir_context, &function->annots, N00BB_WRAP_CALLS_WOVEN_KEY, false)
                && ir_annot_set(analysis->ir_context, &function->annots,
                    (ir_annot_t){.key = N00BB_WRAP_SELECTED_CLAUSE_KEY, .kind = IR_ANNOT_INT,
                        .i = {.mag = UINT64_MAX}});
            function->linkage = IR_LINK_INTERNAL;
        }
        core_list_free(functions);
        if (!reset) return false;
        if (!n00bb_generate_dispatch_adapters(analysis)
            || !n00bb_generate_wrapper_adapters(analysis)) return false;
    }
}

bool
n00bb_weave_function_wrappers(n00bb_link_analysis_t *analysis)
{
    ir_summaries_t *previous = nullptr;
    bool ok = weave_function_wrapper_stages(analysis, &previous);
    ir_summaries_free(previous);
    return ok;
}

bool
n00bb_call_clause_matches(n00bb_link_analysis_t *analysis,
    const n00bb_wrap_declaration_t *wrapper, const n00bb_wrap_clause_t *clause,
    ir_func_t *target, th_type *signature, th_type *inner,
    ir_summaries_t *summaries, const ir_instr_t *site, bool *matches)
{
    core_translation_unit_t *definition = unit_for_symbol(analysis->grammar, &analysis->units, wrapper->symbol);
    *matches = false;
    if (n00bb_wrap_constructor(clause)) {
        th_type *base = inner;
        for (;;) {
            if (!n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, base, nullptr))) break;
            base = th_named_arg(th_resolve(base), 0)->type;
        }
        const th_param *receiver = th_func_param(th_resolve(signature), 0);
        th_type *actual = receiver ? receiver->type : nullptr;
        while (actual && n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, actual, nullptr)))
            actual = th_named_arg(th_resolve(actual), 0)->type;
        if (!actual || !th_same_type(th_resolve(actual), th_resolve(base))) return true;
        *matches = true;
    }
    if (!n00bb_wrap_constructor(clause) && clause->target && !n00bb_wrapper_named_target(analysis, definition,
            child_nt(analysis->grammar, clause->target, CORE_STRING_STATIC("dotted-name")), target, matches)) return false;
    if (clause->target && !*matches) return true;
    if (!handler_signature_matches(analysis, definition, wrapper, clause, target, signature, UINT32_MAX, inner, matches)) return false;
    if (!*matches) return true;
    return n00bb_wrapper_predicate(analysis, definition, clause, clause->predicate,
        target, UINT32_MAX, summaries, site, matches);
}

bool
n00bb_emit_call_interceptor(n00bb_link_analysis_t *analysis, ir_func_t *operation,
    const n00bb_wrap_declaration_t *wrapper, const n00bb_wrap_clause_t *clause,
    ir_func_t *continuation)
{
    ir_func_t *helper = handler_with_resources(analysis, operation, wrapper, clause, continuation);
    if (!helper || (clause->storage != N00BB_STORAGE_INITIALIZE
        && !handler_continuation(analysis, helper, continuation))) return false;
    return emit_handler(analysis, operation, helper)
        && n00bb_coordinate_wrapper_resources(analysis, operation)
        && ir_annot_set(analysis->ir_context, &operation->annots,
            (ir_annot_t){.key = N00BB_WRAP_EVIDENCE_KEY, .kind = IR_ANNOT_STR,
                .s = CORE_STRING_STATIC("    internal call clause: selected\n")})
        && ir_annot_set(analysis->ir_context, &operation->annots,
            (ir_annot_t){.key = N00BB_WRAP_SELECTED_CLAUSE_KEY, .kind = IR_ANNOT_INT, .i = {.mag = clause->ordinal}});
}
