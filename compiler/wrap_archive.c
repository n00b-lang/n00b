#include "wrap_archive.h"

#include <stdlib.h>
#include <string.h>

#include "lib/alloc.h"
#include "lib/byteorder.h"

static void
put_u32(core_buffer_t *buffer, uint32_t value)
{
    uint8_t bytes[4];
    core_le_store_u32(bytes, value);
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

bool
n00bb_wrap_archive_write(core_buffer_t *out,
    const n00bb_wrap_archive_clause_t *clauses, size_t clause_count)
{
    if (!out || (!clauses && clause_count)) return false;
    put_u32(out, (uint32_t)clause_count);
    for (size_t i = 0; i < clause_count; i++) {
        const n00bb_wrap_archive_clause_t *clause = &clauses[i];
        uint8_t flags = (uint8_t)((clause->has_target ? 1u : 0u)
            | (clause->has_predicate ? 2u : 0u)
            | (clause->has_body ? 4u : 0u));
        core_buffer_putc(out, (char)clause->attachment);
        core_buffer_putc(out, (char)flags);
        put_u32(out, clause->ordinal);
        put_text(out, clause->has_target ? clause->target
                                         : (core_string_t){0});
        put_text(out, clause->scope);
        put_u32(out, (uint32_t)clause->keyword_count);
        for (size_t k = 0; k < clause->keyword_count; k++)
            put_text(out, clause->keywords[k]);
        if (clause->has_predicate)
            put_predicate(out, clause->predicate);
    }
    return true;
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

bool
n00bb_wrap_archive_parse(const uint8_t *data, size_t size,
                         n00bb_wrap_archive_t *out)
{
    if (!out || (!data && size)) return false;
    *out = (n00bb_wrap_archive_t){0};
    wrap_cursor_t cursor = {.data = data, .size = size};
    uint32_t count = take_u32(&cursor);
    n00bb_wrap_archive_clause_t *clauses = count
        ? core_alloc_array(n00bb_wrap_archive_clause_t, count) : nullptr;
    if (count && !clauses) return false;
    memset(clauses, 0, count * sizeof(*clauses));
    for (uint32_t i = 0; i < count && !cursor.failed; i++) {
        n00bb_wrap_archive_clause_t *clause = &clauses[i];
        if (cursor.size - cursor.at < 2) {
            cursor.failed = true;
            break;
        }
        clause->attachment = cursor.data[cursor.at++];
        uint8_t flags = cursor.data[cursor.at++];
        clause->has_target = (flags & 1u) != 0;
        clause->has_predicate = (flags & 2u) != 0;
        clause->has_body = (flags & 4u) != 0;
        clause->ordinal = take_u32(&cursor);
        clause->target = take_text(&cursor);
        clause->scope = take_text(&cursor);
        uint32_t keywords = take_u32(&cursor);
        core_string_t *names = keywords
            ? core_alloc_array(core_string_t, keywords) : nullptr;
        if (keywords && !names) {
            cursor.failed = true;
            break;
        }
        for (uint32_t k = 0; k < keywords && !cursor.failed; k++)
            names[k] = take_text(&cursor);
        clause->keywords = names;
        clause->keyword_count = keywords;
        if (clause->has_predicate)
            clause->predicate = take_predicate(&cursor);
    }
    bool ok = !cursor.failed && cursor.at == cursor.size;
    if (!ok) {
        n00bb_wrap_archive_t partial = {
            .clauses = clauses, .clause_count = count};
        n00bb_wrap_archive_free(&partial);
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
    for (size_t i = 0; i < archive->clause_count; i++) {
        n00bb_wrap_archive_clause_t *clause = &archive->clauses[i];
        core_free(clause->target.data);
        core_free(clause->scope.data);
        for (size_t k = 0; k < clause->keyword_count; k++)
            core_free(clause->keywords[k].data);
        core_free((void *)clause->keywords);
        predicate_free((n00bb_wrap_pred_t *)clause->predicate);
    }
    core_free(archive->clauses);
    *archive = (n00bb_wrap_archive_t){0};
}
