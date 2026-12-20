#include <stdio.h>
#include <stdlib.h>

#include "ir/ir.h"
#include "harness.h"

#define S(x) CORE_STRING_STATIC(x)

static uint32_t scalars_in(core_string_t s)
{
    uint32_t k = 0;

    for (size_t i = 0; i < s.u8_bytes; i++) {
        if (((unsigned char)s.data[i] & 0xC0) != 0x80) {
            k++;
        }
    }

    return k;
}

static void locate(core_string_t src, uint32_t byte, uint32_t *line,
                   uint32_t *col)
{
    uint32_t ln = 1;
    uint32_t start = 0;

    for (uint32_t i = 0; i < byte && i < src.u8_bytes; i++) {
        if (src.data[i] == '\n') {
            ln++;
            start = i + 1;
        }
    }

    *line = ln;
    *col  = scalars_in(core_string_slice(src, start, byte - start)) + 1;
}

static bool byte_of(core_string_t text, uint32_t line, uint32_t col,
                    uint32_t *out)
{
    const char *src = text.data;
    size_t      n   = text.u8_bytes;
    uint32_t    ln  = 1;
    size_t      i   = 0;

    while (ln < line) {
        if (i >= n) {
            return false;
        }

        if (src[i++] == '\n') {
            ln++;
        }
    }

    uint32_t c = 1;

    while (c < col) {
        if (i >= n || src[i] == '\n') {
            return false;
        }
        i++;

        while (i < n && ((unsigned char)src[i] & 0xC0) == 0x80) {
            i++;
        }
        c++;
    }

    *out = (uint32_t)i;

    return true;
}

static uint64_t seed = 0x9E3779B97F4A7C15u;

static uint32_t rnd(uint32_t bound)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;

    return bound ? (uint32_t)(seed % bound) : 0;
}

static const core_string_t corpus[] = {
    S("func f() {\n  x = 1\n}\n"),
    S("a\nbb\nccc\ndddd\n"),
    S("caf\xc3\xa9 = 1\nna\xc3\xafve = 2\n"),
    S("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e = 3\nx = 4\n"),
    S("\xf0\x9f\x8e\x89 party\nline two\n"),
    S("no trailing newline"),
};

static void test_roundtrip(void)
{
    ir_ctx_t    *ctx = ir_ctx_new();
    ir_module_t *m   = ir_module_new(ctx, S("m"), &ir_profile_bce, S("test"));

    for (size_t c = 0; c < sizeof(corpus) / sizeof(corpus[0]); c++) {
        core_string_t src = corpus[c];
        size_t        len = src.u8_bytes;
        int32_t       f   = ir_file_add(m, S("probe"));

        for (int trial = 0; trial < 400; trial++) {
            uint32_t sb = rnd((uint32_t)len + 1);
            uint32_t eb = sb + rnd((uint32_t)len + 1 - sb);

            while (sb < len && ((unsigned char)src.data[sb] & 0xC0) == 0x80) {
                sb++;
            }

            while (eb < len && ((unsigned char)src.data[eb] & 0xC0) == 0x80) {
                eb++;
            }

            if (eb < sb) {
                eb = sb;
            }

            uint32_t sl, sc, el, ec;

            locate(src, sb, &sl, &sc);
            locate(src, eb, &el, &ec);

            ir_span_t s = ir_span_make(f, sb, eb, sl, sc, el, ec);

            if (!ir_span_known(s)) {
                check("a span over a real file is known", false);

                return;
            }

            uint32_t back;

            if (!byte_of(src, s.start_line, s.start_col, &back)
                || back != s.start_byte) {
                printf("FAIL  start %u:%u resolves to byte %u, span says %u "
                       "(corpus %zu)\n",
                       s.start_line, s.start_col, back, s.start_byte, c);
                fails++;

                return;
            }

            if (!byte_of(src, s.end_line, s.end_col, &back)
                || back != s.end_byte) {
                printf("FAIL  end %u:%u resolves to byte %u, span says %u "
                       "(corpus %zu)\n",
                       s.end_line, s.end_col, back, s.end_byte, c);
                fails++;

                return;
            }

            if (s.start_byte > s.end_byte) {
                check("a span does not run backwards", false);

                return;
            }
        }
    }

    ir_ctx_free(ctx);
}

static void test_columns_are_scalars(void)
{
    core_string_t src = S("caf\xc3\xa9 = 1\n");
    uint32_t      line, col;

    locate(src, 5, &line, &col);
    check("a two-byte scalar counts as one column",
          line == 1 && col == 5);

    locate(src, 3, &line, &col);
    check("columns before a multibyte scalar are unaffected",
          line == 1 && col == 4);

    core_string_t emoji = S("\xf0\x9f\x8e\x89 x\n");

    locate(emoji, 4, &line, &col);
    check("a four-byte scalar counts as one column",
          line == 1 && col == 2);

    core_string_t two = S("a\nb\n");

    locate(two, 2, &line, &col);
    check("lines are 1-based and reset the column",
          line == 2 && col == 1);

    locate(two, 0, &line, &col);
    check("the first position is 1:1", line == 1 && col == 1);
}

static void test_oracle_disagrees_when_it_should(void)
{
    core_string_t src = S("ab\ncaf\xc3\xa9 x\n");
    uint32_t      b;

    check("the reverse oracle finds a known position",
          byte_of(src, 2, 1, &b) && b == 3);
    check("the reverse oracle counts a multibyte scalar as one column",
          byte_of(src, 2, 5, &b) && b == 8);
    check("the reverse oracle rejects a column past end of line",
          !byte_of(src, 1, 9, &b));
    check("the reverse oracle rejects a line past end of input",
          !byte_of(src, 9, 1, &b));

    uint32_t line, col;

    locate(src, 8, &line, &col);
    check("the two oracles agree on a known case, and are independent",
          line == 2 && col == 5);
}

static void test_clone_file_map(void)
{
    ir_ctx_t *ctx = ir_ctx_new();
    ir_module_t *source = ir_module_new(ctx, S("source"), &ir_profile_bce,
                                        S("test"));
    ir_module_t *destination = ir_module_new(ctx, S("destination"),
                                             &ir_profile_bce, S("test"));
    check("source file ids are established",
          ir_file_add(source, S("dup")) == 0
          && ir_file_add(source, S("other")) == 1);
    check("destination file order differs",
          ir_file_add(destination, S("other")) == 0
          && ir_file_add(destination, S("dup")) == 1);
    th_type *nil = th_name(ir_ctx_types(ctx), S("nil"));
    th_type *signature = th_func_with_error(ir_ctx_types(ctx), nil, nil,
                                            nullptr, 0, nullptr, nullptr, 0);
    ir_func_t *function = ir_func_add(source, S("f"), signature,
                                      IR_LINK_INTERNAL);
    ir_block_t *block = function ? ir_block_add(function, S("entry")) : nullptr;
    ir_instr_t *instruction = block ? ir_instr_add(block, IR_OP_NIL) : nullptr;
    ir_span_t span = ir_span_make(1, 2, 3, 1, 2, 1, 3);
    ir_origin_t *parent = core_alloc(ir_origin_t);
    ir_origin_t *origin = core_alloc(ir_origin_t);
    if (parent) *parent = (ir_origin_t){
        .span = ir_span_make(0, 1, 2, 1, 1, 1, 2)};
    if (origin) *origin = (ir_origin_t){.span = span, .parent = parent};
    if (function) {
        function->span = span;
        function->origin = origin;
    }
    if (instruction) {
        instruction->span = span;
        instruction->origin = origin;
    }
    core_string_t failure = {0};
    ir_func_t *copy = function
        ? ir_func_clone_into(function, destination, S("copy"), nullptr,
              nullptr, 0, &failure) : nullptr;
    check("a function clones with reordered files", copy != nullptr);
    check("function and instruction spans use destination file ids",
          copy && copy->span.file == 0
          && copy->blocks[0]->instrs[0]->span.file == 0);
    check("cloned origins are independent and remapped",
          copy && copy->origin && copy->origin != origin
          && copy->origin->span.file == 0 && copy->origin->parent
          && copy->origin->parent != parent
          && copy->origin->parent->span.file == 1);
    check("mapped paths still name the original files",
          copy && core_string_eq(ir_file_path(destination, copy->span.file),
                                 S("other"))
          && core_string_eq(ir_file_path(destination,
                copy->blocks[0]->instrs[0]->span.file), S("other")));
    core_free(origin);
    core_free(parent);
    ir_ctx_free(ctx);
}

static th_type *list_of(th_ctx *types, th_type *element)
{
    th_arg argument = {.kind = TH_ARG_TYPE, .type = element};
    return th_apply(types, S("List"), &argument, 1);
}

static void test_clone_replacement_skips_source_definition(void)
{
    ir_ctx_t *ctx = ir_ctx_new();
    ir_module_t *source = ir_module_new(ctx, S("definition-source"),
                                        &ir_profile_bce, S("test"));
    ir_module_t *destination = ir_module_new(ctx, S("definition-destination"),
                                             &ir_profile_bce, S("test"));
    th_ctx *types = ir_ctx_types(ctx);
    th_type *parameter = th_var(types);
    th_arg argument = {.kind = TH_ARG_TYPE, .type = parameter};
    th_type *generic_list = th_apply(types, S("List"), &argument, 1);
    th_type *generic_fields = th_apply(types, S("List.__fields"), &argument, 1);
    th_type *generic_definition = th_ind(types, 0, generic_fields);
    th_type *string = th_name(types, S("string"));
    th_type *integer = th_name(types, S("int"));
    th_type *list_string = list_of(types, string);
    th_type *list_integer = list_of(types, integer);
    th_type *slot = th_var_named(types, S("result"));
    th_type *nil = th_name(types, S("nil"));
    th_type *signature = th_func_with_error(types, nil, nil,
                                            nullptr, 0, nullptr, nullptr, 0);
    ir_func_t *function = ir_func_add(source, S("generic"), signature,
                                      IR_LINK_INTERNAL);
    check("a generic source definition is established",
          generic_list && generic_definition
          && ir_type_define(source, generic_list, generic_definition)
          && slot && th_var_bind(slot, list_string)
          && function && ir_param_add(function, S("value"), slot));
    core_string_t failure = {0};
    const th_type *from[] = {slot};
    th_type *to_integer[] = {integer};
    ir_func_t *integer_copy = function
        ? ir_func_clone_into(function, destination, S("integer-copy"),
              from, to_integer, 1, &failure) : nullptr;
    check("a whole-variable scalar replacement clones",
          integer_copy != nullptr);
    check("a scalar replacement does not inherit the source definition",
          integer_copy && !th_type_definition(types, integer));
    th_type *to_list[] = {list_integer};
    ir_func_t *list_copy = function
        ? ir_func_clone_into(function, destination, S("list-copy"),
              from, to_list, 1, &failure) : nullptr;
    argument.type = integer;
    th_type *fields_integer = th_apply(types, S("List.__fields"), &argument, 1);
    th_type *expected = th_ind(types, 0, fields_integer);
    th_type *actual = ir_type_definition(destination, list_integer);
    check("a same-head whole-variable replacement clones", list_copy != nullptr);
    check("a same-head replacement uses its own generic definition",
          actual && th_hash(types, actual) == th_hash(types, expected));
    ir_ctx_free(ctx);
}

int main(void)
{
    test_clone_replacement_skips_source_definition();
    test_clone_file_map();
    test_columns_are_scalars();
    test_oracle_disagrees_when_it_should();
    test_roundtrip();

    return report("ir spans");
}
