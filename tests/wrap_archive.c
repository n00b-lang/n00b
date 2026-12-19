#include "wrap_archive.h"

#include <stdio.h>
#include <string.h>

#define S(lit) core_string_borrow(lit, sizeof(lit) - 1)

static int failures = 0;

static void
check(bool condition, const char *label)
{
    if (condition) return;
    fprintf(stderr, "FAIL: %s\n", label);
    failures++;
}

static bool
pred_eq(const n00bb_wrap_pred_t *left, const n00bb_wrap_pred_t *right)
{
    if (!left || !right) return left == right;
    if (left->op != right->op || left->child_count != right->child_count)
        return false;
    for (size_t i = 0; i < left->child_count; i++)
        if (!pred_eq(left->children[i], right->children[i])) return false;
    return true;
}

int
main(void)
{
    n00bb_wrap_pred_t may_write = {.op = N00BB_WRAP_PRED_MAY_WRITE};
    n00bb_wrap_pred_t may_read = {.op = N00BB_WRAP_PRED_MAY_READ};
    n00bb_wrap_pred_t *not_child[] = {&may_read};
    n00bb_wrap_pred_t not_read = {.op = N00BB_WRAP_PRED_NOT,
        .children = not_child, .child_count = 1};
    n00bb_wrap_pred_t *and_children[] = {&may_write, &not_read};
    n00bb_wrap_pred_t guard = {.op = N00BB_WRAP_PRED_AND,
        .children = and_children, .child_count = 2};
    core_string_t keywords[] = {S("tag"), S("level")};
    n00bb_wrap_archive_clause_t clauses[] = {
        {
            .target = S("write"), .scope = S("module"),
            .keywords = keywords, .keyword_count = 2,
            .predicate = &guard, .ordinal = 7,
            .attachment = 0, .has_target = true, .has_predicate = true,
            .has_body = true,
        },
        {
            .scope = {0}, .keywords = nullptr, .keyword_count = 0,
            .predicate = nullptr, .ordinal = 3,
            .attachment = 1, .has_target = false, .has_predicate = false,
            .has_body = false,
        },
    };
    core_buffer_t buffer = {0};
    check(n00bb_wrap_archive_write(&buffer, clauses, 2), "write");
    n00bb_wrap_archive_t archive = {0};
    check(n00bb_wrap_archive_parse((const uint8_t *)buffer.data,
        buffer.byte_len, &archive), "parse");
    check(archive.clause_count == 2, "clause count");
    if (archive.clause_count == 2) {
        const n00bb_wrap_archive_clause_t *first = &archive.clauses[0];
        check(first->has_target && first->has_predicate && first->has_body,
              "first flags");
        check(first->attachment == 0 && first->ordinal == 7, "first scalars");
        check(core_string_eq(first->target, S("write")), "first target");
        check(core_string_eq(first->scope, S("module")), "first scope");
        check(first->keyword_count == 2
            && core_string_eq(first->keywords[0], S("tag"))
            && core_string_eq(first->keywords[1], S("level")),
            "first keywords");
        check(pred_eq(first->predicate, &guard), "first predicate");
        const n00bb_wrap_archive_clause_t *second = &archive.clauses[1];
        check(!second->has_target && !second->has_predicate
            && !second->has_body, "second flags");
        check(second->attachment == 1 && second->ordinal == 3,
              "second scalars");
        check(!second->target.data && !second->scope.data
            && !second->keyword_count && !second->predicate,
              "second emptiness");
    }
    n00bb_wrap_archive_free(&archive);
    n00bb_wrap_archive_t truncated = {0};
    check(!n00bb_wrap_archive_parse((const uint8_t *)buffer.data,
        buffer.byte_len - 1, &truncated), "truncated rejected");
    check(!n00bb_wrap_archive_parse((const uint8_t *)"\x04", 1, &truncated),
          "tiny rejected");
    core_buffer_release(&buffer);
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
