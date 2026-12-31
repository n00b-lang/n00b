#include "wrap_archive.h"

#include <stdlib.h>
#include <string.h>

#include "lib/alloc.h"
#include "lib/byteorder.h"

#define N00BB_WRAP_MODULE_MAGIC UINT32_C(0x31415257)

static void
put_u32(core_buffer_t *buffer, uint32_t value)
{
    uint8_t bytes[4];
    core_le_store_u32(bytes, value);
    core_buffer_append(buffer, (const char *)bytes, sizeof(bytes));
}

static void
put_u64(core_buffer_t *buffer, uint64_t value)
{
    uint8_t bytes[8];
    core_le_store_u64(bytes, value);
    core_buffer_append(buffer, (const char *)bytes, sizeof(bytes));
}

static void
put_text(core_buffer_t *buffer, core_string_t text)
{
    put_u32(buffer, (uint32_t)text.u8_bytes);
    core_buffer_append(buffer, text.data, text.u8_bytes);
}

static void
put_predicate(core_buffer_t *buffer, const n00bb_wrap_pred_t *predicate)
{
    core_buffer_putc(buffer, (char)predicate->op);
    if (predicate->op == N00BB_WRAP_PRED_NOT) {
        put_predicate(buffer, predicate->children[0]);
        return;
    }
    if (predicate->op != N00BB_WRAP_PRED_AND
        && predicate->op != N00BB_WRAP_PRED_OR)
        return;
    put_u32(buffer, (uint32_t)predicate->child_count);
    for (size_t i = 0; i < predicate->child_count; i++)
        put_predicate(buffer, predicate->children[i]);
}

static void
put_clause(core_buffer_t *out, const n00bb_wrap_archive_clause_t *clause)
{
    uint8_t flags = (uint8_t)((clause->has_target ? 1u : 0u)
        | (clause->has_predicate ? 2u : 0u) | (clause->has_body ? 4u : 0u)
        | (clause->proceeds ? 8u : 0u));
    core_buffer_putc(out, (char)clause->attachment);
    core_buffer_putc(out, (char)flags);
    put_u32(out, clause->ordinal);
    put_text(out, clause->has_target ? clause->target : (core_string_t){0});
    put_text(out, clause->scope);
    put_u32(out, clause->receiver_index);
    put_u32(out, (uint32_t)clause->keyword_count);
    for (size_t k = 0; k < clause->keyword_count; k++)
        put_text(out, clause->keywords[k]);
    if (clause->has_predicate) put_predicate(out, clause->predicate);
    put_u32(out, (uint32_t)clause->template_count);
    for (size_t t = 0; t < clause->template_count; t++) {
        const n00bb_wrap_archive_template_t *item = &clause->templates[t];
        put_text(out, item->method);
        put_text(out, item->function_name);
        put_u64(out, item->forward_start);
        put_u64(out, item->forward_count);
        put_u64(out, item->optional_mask);
        put_u64(out, item->mode_bits);
        put_u32(out, item->layer_index);
        core_buffer_putc(out, item->record_inner ? 1 : 0);
        core_buffer_putc(out, item->exact ? 1 : 0);
        core_buffer_putc(out, item->deferred ? 1 : 0);
    }
}

bool
n00bb_wrap_archive_write(core_buffer_t *out,
    const n00bb_wrap_archive_clause_t *clauses, size_t clause_count)
{
    if (!out || (!clauses && clause_count)) return false;
    put_u32(out, (uint32_t)clause_count);
    for (size_t i = 0; i < clause_count; i++) put_clause(out, &clauses[i]);
    return true;
}

bool
n00bb_wrap_archive_module_write(th_ctx *types, core_buffer_t *out,
    const n00bb_wrap_archive_declaration_t *declarations, size_t count)
{
    if (!types || !out || (!declarations && count)) return false;
    th_type_writer_t *writer = th_type_writer_new(types);
    if (!writer) return false;
    for (size_t d = 0; d < count; d++) {
        for (size_t f = 0; f < declarations[d].field_count; f++) {
            n00bb_wrap_archive_field_t *field =
                (n00bb_wrap_archive_field_t *)&declarations[d].fields[f];
            field->type_index = field->type
                ? th_type_writer_add(writer, field->type) : 0;
        }
        for (size_t c = 0; c < declarations[d].clause_count; c++) {
            n00bb_wrap_archive_clause_t *clause =
                (n00bb_wrap_archive_clause_t *)&declarations[d].clauses[c];
            clause->receiver_index = clause->receiver
                ? th_type_writer_add(writer, clause->receiver) : 0;
            for (size_t t = 0; t < clause->template_count; t++) {
                n00bb_wrap_archive_template_t *item =
                    (n00bb_wrap_archive_template_t *)&clause->templates[t];
                item->layer_index = item->layer
                    ? th_type_writer_add(writer, item->layer) : 0;
            }
        }
    }
    put_u32(out, N00BB_WRAP_MODULE_MAGIC);
    put_u32(out, (uint32_t)count);
    for (size_t d = 0; d < count; d++) {
        put_text(out, declarations[d].name);
        put_u32(out, (uint32_t)declarations[d].field_count);
        for (size_t f = 0; f < declarations[d].field_count; f++) {
            put_text(out, declarations[d].fields[f].name);
            put_u32(out, declarations[d].fields[f].type_index);
            core_buffer_putc(out, declarations[d].fields[f].private ? 1 : 0);
        }
        put_u32(out, (uint32_t)declarations[d].clause_count);
        for (size_t c = 0; c < declarations[d].clause_count; c++)
            put_clause(out, &declarations[d].clauses[c]);
    }
    core_buffer_t table = {0};
    bool ok = th_type_writer_finish(writer, &table);
    th_type_writer_free(writer);
    if (ok) {
        put_u32(out, (uint32_t)table.byte_len);
        core_buffer_append(out, table.data, table.byte_len);
    }
    core_buffer_release(&table);
    return ok;
}

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t at;
    bool failed;
} wrap_cursor_t;

static uint32_t
take_u32(wrap_cursor_t *cursor)
{
    if (cursor->size - cursor->at < 4) {
        cursor->failed = true;
        return 0;
    }
    uint32_t value = core_le_load_u32(cursor->data + cursor->at);
    cursor->at += 4;
    return value;
}

static uint64_t
take_u64(wrap_cursor_t *cursor)
{
    if (cursor->size - cursor->at < 8) {
        cursor->failed = true;
        return 0;
    }
    uint64_t value = core_le_load_u64(cursor->data + cursor->at);
    cursor->at += 8;
    return value;
}

static core_string_t
take_text(wrap_cursor_t *cursor)
{
    uint32_t length = take_u32(cursor);
    if (cursor->failed || length > cursor->size - cursor->at) {
        cursor->failed = true;
        return (core_string_t){0};
    }
    if (!length) return (core_string_t){0};
    char *copy = core_alloc_array(char, length);
    if (!copy) {
        cursor->failed = true;
        return (core_string_t){0};
    }
    memcpy(copy, cursor->data + cursor->at, length);
    cursor->at += length;
    return core_string_borrow(copy, length);
}

static n00bb_wrap_pred_t *
take_predicate(wrap_cursor_t *cursor)
{
    if (cursor->size - cursor->at < 1) {
        cursor->failed = true;
        return nullptr;
    }
    uint8_t op = cursor->data[cursor->at++];
    if (op > N00BB_WRAP_PRED_OR) {
        cursor->failed = true;
        return nullptr;
    }
    n00bb_wrap_pred_t *predicate = core_alloc(n00bb_wrap_pred_t);
    if (!predicate) {
        cursor->failed = true;
        return nullptr;
    }
    *predicate = (n00bb_wrap_pred_t){.op = op};
    size_t count = op == N00BB_WRAP_PRED_NOT ? 1
        : op == N00BB_WRAP_PRED_AND || op == N00BB_WRAP_PRED_OR
            ? take_u32(cursor) : 0;
    if (cursor->failed) return predicate;
    n00bb_wrap_pred_t **children = count
        ? core_alloc_array(n00bb_wrap_pred_t *, count) : nullptr;
    if (count && !children) {
        cursor->failed = true;
        return predicate;
    }
    memset(children, 0, count * sizeof(*children));
    for (size_t i = 0; i < count; i++) {
        children[i] = cursor->failed ? nullptr : take_predicate(cursor);
        if (cursor->failed) break;
    }
    predicate->children = children;
    predicate->child_count = count;
    return predicate;
}

static void
predicate_free(n00bb_wrap_pred_t *predicate)
{
    if (!predicate) return;
    for (size_t i = 0; i < predicate->child_count; i++)
        predicate_free(predicate->children[i]);
    core_free((void *)predicate->children);
    core_free(predicate);
}

static void
take_clause(wrap_cursor_t *cursor, n00bb_wrap_archive_clause_t *clause)
{
    if (cursor->size - cursor->at < 2) {
        cursor->failed = true;
        return;
    }
    clause->attachment = cursor->data[cursor->at++];
    uint8_t flags = cursor->data[cursor->at++];
    clause->has_target = (flags & 1u) != 0;
    clause->has_predicate = (flags & 2u) != 0;
    clause->has_body = (flags & 4u) != 0;
    clause->proceeds = (flags & 8u) != 0;
    clause->ordinal = take_u32(cursor);
    clause->target = take_text(cursor);
    clause->scope = take_text(cursor);
    clause->receiver_index = take_u32(cursor);
    uint32_t keywords = take_u32(cursor);
    core_string_t *names = keywords
        ? core_alloc_array(core_string_t, keywords) : nullptr;
    if (keywords && !names) {
        cursor->failed = true;
        return;
    }
    for (uint32_t k = 0; k < keywords && !cursor->failed; k++)
        names[k] = take_text(cursor);
    clause->keywords = names;
    clause->keyword_count = keywords;
    if (clause->has_predicate) clause->predicate = take_predicate(cursor);
    uint32_t templates = take_u32(cursor);
    n00bb_wrap_archive_template_t *items = templates
        ? core_alloc_array(n00bb_wrap_archive_template_t, templates) : nullptr;
    if (templates && !items) {
        cursor->failed = true;
        return;
    }
    memset(items, 0, templates * sizeof(*items));
    for (uint32_t t = 0; t < templates && !cursor->failed; t++) {
        items[t].method = take_text(cursor);
        items[t].function_name = take_text(cursor);
        items[t].forward_start = (size_t)take_u64(cursor);
        items[t].forward_count = (size_t)take_u64(cursor);
        items[t].optional_mask = take_u64(cursor);
        items[t].mode_bits = take_u64(cursor);
        items[t].layer_index = take_u32(cursor);
        if (cursor->size - cursor->at < 3) {
            cursor->failed = true;
            break;
        }
        items[t].record_inner = cursor->data[cursor->at++] != 0;
        items[t].exact = cursor->data[cursor->at++] != 0;
        items[t].deferred = cursor->data[cursor->at++] != 0;
    }
    clause->templates = items;
    clause->template_count = templates;
}

static void
clause_free(n00bb_wrap_archive_clause_t *clause)
{
    core_free(clause->target.data);
    core_free(clause->scope.data);
    for (size_t k = 0; k < clause->keyword_count; k++)
        core_free(clause->keywords[k].data);
    core_free((void *)clause->keywords);
    predicate_free((n00bb_wrap_pred_t *)clause->predicate);
    for (size_t t = 0; t < clause->template_count; t++) {
        core_free(clause->templates[t].method.data);
        core_free(clause->templates[t].function_name.data);
    }
    core_free((void *)clause->templates);
}

static n00bb_wrap_archive_clause_t *
take_clauses(wrap_cursor_t *cursor, uint32_t count)
{
    n00bb_wrap_archive_clause_t *clauses = count
        ? core_alloc_array(n00bb_wrap_archive_clause_t, count) : nullptr;
    if (count && !clauses) {
        cursor->failed = true;
        return nullptr;
    }
    memset(clauses, 0, count * sizeof(*clauses));
    for (uint32_t i = 0; i < count && !cursor->failed; i++)
        take_clause(cursor, &clauses[i]);
    return clauses;
}

static void
free_clauses(n00bb_wrap_archive_clause_t *clauses, size_t count)
{
    for (size_t i = 0; i < count; i++) clause_free(&clauses[i]);
    core_free(clauses);
}

bool
n00bb_wrap_archive_parse(const uint8_t *data, size_t size,
                         n00bb_wrap_archive_t *out)
{
    if (!out || (!data && size)) return false;
    *out = (n00bb_wrap_archive_t){0};
    wrap_cursor_t cursor = {.data = data, .size = size};
    uint32_t count = take_u32(&cursor);
    n00bb_wrap_archive_clause_t *clauses = take_clauses(&cursor, count);
    bool ok = !cursor.failed && cursor.at == cursor.size;
    if (!ok) {
        free_clauses(clauses, count);
        return false;
    }
    out->clauses = clauses;
    out->clause_count = count;
    return true;
}

void
n00bb_wrap_archive_free(n00bb_wrap_archive_t *archive)
{
    if (!archive) return;
    free_clauses(archive->clauses, archive->clause_count);
    *archive = (n00bb_wrap_archive_t){0};
}

bool
n00bb_wrap_archive_module_supported(const uint8_t *data, size_t size)
{
    return size >= 8 && data
        && core_le_load_u32(data) == N00BB_WRAP_MODULE_MAGIC;
}

bool
n00bb_wrap_archive_module_parse(th_ctx *types, const uint8_t *data,
                                size_t size, n00bb_wrap_archive_module_t *out)
{
    if (!types || !out || !n00bb_wrap_archive_module_supported(data, size))
        return false;
    *out = (n00bb_wrap_archive_module_t){0};
    wrap_cursor_t cursor = {.data = data, .size = size, .at = 4};
    uint32_t count = take_u32(&cursor);
    n00bb_wrap_archive_declaration_t *declarations = count
        ? core_alloc_array(n00bb_wrap_archive_declaration_t, count) : nullptr;
    if (count && !declarations) return false;
    memset(declarations, 0, count * sizeof(*declarations));
    for (uint32_t d = 0; d < count && !cursor.failed; d++) {
        declarations[d].name = take_text(&cursor);
        uint32_t fields = take_u32(&cursor);
        n00bb_wrap_archive_field_t *field_items = fields
            ? core_alloc_array(n00bb_wrap_archive_field_t, fields) : nullptr;
        if (fields && !field_items) {
            cursor.failed = true;
            break;
        }
        memset(field_items, 0, fields * sizeof(*field_items));
        for (uint32_t f = 0; f < fields && !cursor.failed; f++) {
            field_items[f].name = take_text(&cursor);
            field_items[f].type_index = take_u32(&cursor);
            if (cursor.size - cursor.at < 1) {
                cursor.failed = true;
                break;
            }
            field_items[f].private = cursor.data[cursor.at++] != 0;
        }
        declarations[d].fields = field_items;
        declarations[d].field_count = fields;
        uint32_t clauses = take_u32(&cursor);
        declarations[d].clauses = take_clauses(&cursor, clauses);
        declarations[d].clause_count = clauses;
    }
    uint32_t table_bytes = take_u32(&cursor);
    if (cursor.failed || table_bytes > cursor.size - cursor.at) {
        n00bb_wrap_archive_module_t partial = {
            .declarations = declarations, .declaration_count = count};
        n00bb_wrap_archive_module_free(&partial);
        return false;
    }
    th_type_reader_t *reader = th_type_reader_open(types, cursor.data + cursor.at,
        table_bytes, nullptr);
    cursor.at += table_bytes;
    for (uint32_t d = 0; reader && d < count; d++) {
        for (size_t f = 0; f < declarations[d].field_count; f++)
            declarations[d].fields[f].type = declarations[d].fields[f].type_index
                ? th_type_reader_get(reader,
                      declarations[d].fields[f].type_index) : nullptr;
        for (size_t c = 0; c < declarations[d].clause_count; c++) {
            n00bb_wrap_archive_clause_t *clause = &declarations[d].clauses[c];
            clause->receiver = clause->receiver_index
                ? th_type_reader_get(reader, clause->receiver_index) : nullptr;
            for (size_t t = 0; t < clause->template_count; t++) {
                n00bb_wrap_archive_template_t *item =
                    (n00bb_wrap_archive_template_t *)&clause->templates[t];
                if (item->layer_index)
                    item->layer = th_type_reader_get(reader,
                                                     item->layer_index);
            }
        }
    }
    th_type_reader_free(reader);
    bool ok = reader && !cursor.failed && cursor.at == cursor.size;
    if (!ok) {
        n00bb_wrap_archive_module_t partial = {
            .declarations = declarations, .declaration_count = count};
        n00bb_wrap_archive_module_free(&partial);
        return false;
    }
    out->declarations = declarations;
    out->declaration_count = count;
    return true;
}

void
n00bb_wrap_archive_module_free(n00bb_wrap_archive_module_t *archive)
{
    if (!archive) return;
    for (size_t d = 0; d < archive->declaration_count; d++) {
        n00bb_wrap_archive_declaration_t *declaration =
            &archive->declarations[d];
        core_free(declaration->name.data);
        for (size_t f = 0; f < declaration->field_count; f++)
            core_free(declaration->fields[f].name.data);
        core_free(declaration->fields);
        free_clauses(declaration->clauses, declaration->clause_count);
    }
    core_free(archive->declarations);
    *archive = (n00bb_wrap_archive_module_t){0};
}
