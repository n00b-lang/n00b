#include "native_dependencies.h"
#include "compiler_native_roots.h"
#include "runtime_native_roots.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib/alloc.h"
#include "lib/buffer.h"
#include "lib/dict.h"
#include "lib/list.h"
#include "lib/hash.h"
#include "lib/object_section.h"

#define NATIVE_MANIFEST_MAGIC UINT32_C(0x4e444550)
#define NATIVE_MANIFEST_VERSION UINT32_C(2)

core_list_decl(uint64_t);

typedef struct {
    core_string_t owner;
    uint64_t native_key;
    core_list_t(core_string_t) definitions;
    core_list_t(core_string_t) exports;
    core_list_t(core_string_t) references;
    core_list_t(uint64_t) reference_providers;
} native_object_record_t;
core_list_decl(native_object_record_t);
core_list_decl(size_t);

struct n00bb_native_dependencies_t {
    core_list_t(native_object_record_t) records;
    core_dict_t providers;
    size_t definitions;
    size_t references;
    size_t duplicates;
    size_t missing;
    bool verbose;
    bool finished;
};

static core_string_t
symbol_text(const core_object_symbol_name_t *name,
            core_target_object_format_t format)
{
    size_t at = format == CORE_TARGET_OBJECT_MACH_O && name->length > 1
            && name->bytes[0] == '_'
        ? 1 : 0;
    return core_string_dup(core_string_borrow(
        (const char *)name->bytes + at, name->length - at));
}

static bool
name_listed(const core_list_t(core_string_t) *names, core_string_t name)
{
    for (size_t i = 0; i < names->len; i++)
        if (core_string_eq(names->data[i], name)) return true;
    return false;
}

static void
add_name(core_list_t(core_string_t) *names, core_string_t name)
{
    if (name_listed(names, name)) {
        core_free(name.data);
        return;
    }
    core_list_push(*names, name);
}

static void
add_reference(native_object_record_t *record, core_string_t name)
{
    if (name_listed(&record->references, name)) {
        core_free(name.data);
        return;
    }
    core_list_push(record->references, name);
    core_list_push(record->reference_providers, UINT64_C(0));
}

static bool
qualified_symbol(core_string_t name)
{
    for (size_t i = 0; i < name.u8_bytes; i++)
        if (name.data[i] == '.') return true;
    return false;
}

static void
record_init(native_object_record_t *record, core_string_t owner)
{
    *record = (native_object_record_t){
        .owner = core_string_dup(owner),
        .definitions = core_list_new(core_string_t),
        .exports = core_list_new(core_string_t),
        .references = core_list_new(core_string_t),
        .reference_providers = core_list_new(uint64_t),
    };
}

static void
record_release(native_object_record_t *record)
{
    core_free(record->owner.data);
    for (size_t i = 0; i < record->definitions.len; i++)
        core_free(record->definitions.data[i].data);
    for (size_t i = 0; i < record->exports.len; i++)
        core_free(record->exports.data[i].data);
    for (size_t i = 0; i < record->references.len; i++)
        core_free(record->references.data[i].data);
    core_list_free(record->definitions);
    core_list_free(record->exports);
    core_list_free(record->references);
    core_list_free(record->reference_providers);
}

static bool
inspect_object(native_object_record_t *record, const void *object,
               size_t object_bytes, core_target_object_format_t format)
{
    uint32_t section_count = 0;
    bool valid = core_object_section_count(object, object_bytes, format,
                                           &section_count);
    bool symbols = false;
    for (uint32_t s = 1; valid && !symbols && s <= section_count; s++) {
        core_object_section_t section;
        uint32_t count = 0;
        if (!core_object_section_at(object, object_bytes, format, s, &section)
            || !core_object_symbol_count(object, object_bytes, format,
                                         &section, &count)) continue;
        symbols = true;
        uint32_t index = 0;
        core_object_symbol_t symbol;
        while (core_object_symbol_next(object, object_bytes, format, &section,
                                       &index, &symbol)) {
            if (!symbol.native_section_index) continue;
            core_string_t name = symbol_text(&symbol.name, format);
            if (!name.data) continue;
            bool known = name_listed(&record->definitions, name);
            add_name(&record->definitions, core_string_dup(name));
            if (symbol.exported && !known)
                add_name(&record->exports, core_string_dup(name));
            core_free(name.data);
        }
    }
    for (uint32_t s = 1; valid && s <= section_count; s++) {
        core_object_section_t section;
        if (!core_object_section_at(object, object_bytes, format, s, &section))
            continue;
        for (uint32_t i = 0; i < section.relocation_count; i++) {
            core_object_relocation_t relocation;
            core_object_symbol_name_t name;
            if (!core_object_relocation_at(&section, format, i, &relocation)
                || relocation.target_is_section
                || !core_object_symbol_name_at(object, object_bytes, format,
                    &section, relocation.native_symbol_index, &name)) continue;
            core_string_t text = symbol_text(&name, format);
            if (!text.data) continue;
            if (!name_listed(&record->definitions, text))
                add_reference(record, text);
            else core_free(text.data);
        }
    }
    return valid && symbols;
}

static void
manifest_encode(const native_object_record_t *record, core_buffer_t *out)
{
    core_put_u32(out, NATIVE_MANIFEST_MAGIC);
    core_put_u32(out, NATIVE_MANIFEST_VERSION);
    core_put_u32(out, (uint32_t)record->exports.len);
    for (size_t i = 0; i < record->exports.len; i++)
        core_put_text(out, record->exports.data[i]);
    core_put_u32(out, (uint32_t)record->references.len);
    for (size_t i = 0; i < record->references.len; i++) {
        core_put_text(out, record->references.data[i]);
        uint64_t provider = i < record->reference_providers.len
            ? record->reference_providers.data[i] : 0;
        core_put_u64(out, provider);
    }
}

n00bb_native_dependencies_t *
n00bb_native_dependencies_new(bool enabled, bool verbose)
{
    if (!enabled) return nullptr;
    n00bb_native_dependencies_t *report =
        core_alloc(n00bb_native_dependencies_t);
    report->verbose = verbose;
    report->records = core_list_new(native_object_record_t);
    core_dict_init_string(&report->providers);
    return report;
}

void
n00bb_native_dependencies_free(n00bb_native_dependencies_t *report)
{
    if (!report) return;
    for (size_t i = 0; i < report->records.len; i++)
        record_release(&report->records.data[i]);
    core_list_free(report->records);
    core_dict_foreach(&report->providers, entry)
        core_dict_string_key_free(entry->key);
    core_dict_free(&report->providers);
    core_free(report);
}

static bool
manifest_decode(native_object_record_t *record, const uint8_t *manifest,
                size_t manifest_bytes)
{
    core_byte_cursor_t in = core_cursor(manifest, manifest_bytes);
    bool valid = core_cursor_u32(&in) == NATIVE_MANIFEST_MAGIC
        && core_cursor_u32(&in) == NATIVE_MANIFEST_VERSION;
    uint32_t exports = core_cursor_u32(&in);
    for (uint32_t i = 0; valid && !in.failed && i < exports; i++)
        add_name(&record->exports,
                 core_string_dup(core_cursor_text(&in)));
    uint32_t references = core_cursor_u32(&in);
    for (uint32_t i = 0; valid && !in.failed && i < references; i++) {
        core_string_t name = core_string_dup(core_cursor_text(&in));
        uint64_t provider = core_cursor_u64(&in);
        add_reference(record, name);
        if (record->reference_providers.len)
            record->reference_providers.data[
                record->reference_providers.len - 1] = provider;
    }
    return valid && !in.failed && in.at == in.end;
}

bool
n00bb_native_dependencies_validate(const uint8_t *manifest,
    size_t manifest_bytes, const void *object, size_t object_bytes,
    core_target_object_format_t format)
{
    if (!manifest) return false;
    native_object_record_t actual, stored;
    record_init(&actual, CORE_STRING_STATIC(""));
    record_init(&stored, CORE_STRING_STATIC(""));
    bool valid = inspect_object(&actual, object, object_bytes, format)
        && manifest_decode(&stored, manifest, manifest_bytes);
    for (size_t i = 0; i < stored.reference_providers.len; i++)
        stored.reference_providers.data[i] = 0;
    core_buffer_t expected = {0}, encoded = {0};
    if (valid) {
        manifest_encode(&actual, &expected);
        manifest_encode(&stored, &encoded);
    }
    valid = valid && expected.byte_len == encoded.byte_len
        && !memcmp(expected.data, encoded.data, encoded.byte_len);
    core_buffer_release(&expected);
    core_buffer_release(&encoded);
    record_release(&actual);
    record_release(&stored);
    return valid;
}

void
n00bb_native_dependencies_note(n00bb_native_dependencies_t *report,
    core_string_t owner, uint64_t native_key, const void *object,
    size_t object_bytes, core_target_object_format_t format,
    core_buffer_t *manifest)
{
    if (!report || report->finished) return;
    native_object_record_t record;
    record_init(&record, owner);
    record.native_key = native_key;
    bool valid = inspect_object(&record, object, object_bytes, format);
    if (manifest && valid) manifest_encode(&record, manifest);
    core_list_push(report->records, record);
    native_object_record_t *stored =
        &report->records.data[report->records.len - 1];
    report->definitions += stored->exports.len;
    report->references += stored->references.len;
    for (size_t i = 0; i < stored->exports.len; i++) {
        core_string_t name = stored->exports.data[i];
        bool found = false;
        uintptr_t previous = (uintptr_t)core_dict_get(&report->providers,
                                                      &name, &found);
        if (found && previous != report->records.len) {
            report->duplicates++;
            if (report->verbose)
                fprintf(stderr, "PROFILE native-duplicate %.*s\n",
                        (int)name.u8_bytes, name.data);
            continue;
        }
        core_dict_put(&report->providers, core_dict_string_key_copy(name),
                      (void *)(uintptr_t)report->records.len);
        if (report->verbose)
            fprintf(stderr, "PROFILE native-def %.*s %.*s\n",
                    (int)owner.u8_bytes, owner.data,
                    (int)name.u8_bytes, name.data);
    }
    if (report->verbose)
        for (size_t i = 0; i < stored->references.len; i++) {
            core_string_t name = stored->references.data[i];
            fprintf(stderr, "PROFILE native-ref %.*s %.*s\n",
                    (int)owner.u8_bytes, owner.data,
                    (int)name.u8_bytes, name.data);
        }
    if (report->verbose && !valid)
        fprintf(stderr, "PROFILE native-dependency-error %.*s\n",
                (int)owner.u8_bytes, owner.data);
}

uint64_t
n00bb_native_object_key(uint64_t semantic, core_string_t module,
    const void *object, size_t object_bytes, const void *abi,
    size_t abi_bytes, const void *mutators, size_t mutators_bytes)
{
    core_buffer_t input = {0};
    core_buffer_puts(&input, "n00b.native.object.v2");
    core_put_u64(&input, semantic);
    core_put_text(&input, module);
    core_put_bytes(&input, object, object_bytes);
    core_put_bytes(&input, abi, abi_bytes);
    core_put_bytes(&input, mutators, mutators_bytes);
    uint64_t key = core_xxh3_64bits_raw(input.data, input.byte_len);
    core_buffer_release(&input);
    return key;
}

void
n00bb_native_dependencies_resolve(n00bb_native_dependencies_t *report,
    n00bb_cache_module_object_t *objects, size_t object_count)
{
    if (!report) return;
    for (size_t i = 0; i < report->records.len; i++) {
        native_object_record_t *record = &report->records.data[i];
        for (size_t n = 0; n < record->references.len; n++) {
            core_string_t name = record->references.data[n];
            bool found = false;
            uintptr_t provider = (uintptr_t)core_dict_get(&report->providers,
                                                          &name, &found);
            if (!found || !provider) continue;
            native_object_record_t *target =
                &report->records.data[(size_t)provider - 1];
            record->reference_providers.data[n] = target->native_key;
            if (report->verbose)
                fprintf(stderr, "PROFILE native-edge %.*s %.*s %016llx\n",
                    (int)record->owner.u8_bytes, record->owner.data,
                    (int)name.u8_bytes, name.data,
                    (unsigned long long)target->native_key);
        }
    }
    for (size_t i = 0; i < object_count; i++) {
        n00bb_cache_module_object_t *object = &objects[i];
        for (size_t r = 0; r < report->records.len; r++) {
            native_object_record_t *record = &report->records.data[r];
            if (record->native_key != object->native_key
                || !core_string_eq(record->owner, object->module)) continue;
            core_buffer_t encoded = {0};
            manifest_encode(record, &encoded);
            free((void *)object->dependencies);
            object->dependencies = (const uint8_t *)encoded.data;
            object->dependencies_bytes = encoded.byte_len;
            break;
        }
    }
}

void
n00bb_native_dependencies_use_stored(n00bb_native_dependencies_t *report,
    uint64_t native_key, const uint8_t *manifest, size_t manifest_bytes)
{
    if (!report || !manifest) return;
    native_object_record_t stored;
    record_init(&stored, CORE_STRING_STATIC(""));
    if (!manifest_decode(&stored, manifest, manifest_bytes)) {
        record_release(&stored);
        return;
    }
    for (size_t r = 0; r < report->records.len; r++) {
        native_object_record_t *record = &report->records.data[r];
        if (record->native_key != native_key) continue;
        for (size_t i = 0; i < stored.references.len; i++)
            for (size_t n = 0; n < record->references.len; n++)
                if (core_string_eq(stored.references.data[i],
                                   record->references.data[n]))
                    record->reference_providers.data[n] =
                        stored.reference_providers.data[i];
    }
    record_release(&stored);
}

bool
n00bb_native_dependencies_adopt(n00bb_native_dependencies_t *report,
    n00bb_cache_t *cache, core_target_object_format_t format,
    core_list_t(n00bb_cache_module_object_t) *adopted)
{
    if (!report || !cache || !adopted) return true;
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    bool complete = true;
    for (size_t r = 0; r < report->records.len; r++) {
        for (size_t n = 0; n < report->records.data[r].references.len; n++) {
            core_string_t name = report->records.data[r].references.data[n];
            if (core_dict_contains(&report->providers, &name)) continue;
            uint64_t key = report->records.data[r].reference_providers.data[n];
            if (!key || core_dict_contains(&seen, (const void *)(uintptr_t)key))
                continue;
            n00bb_cache_module_object_t object = {0};
            if (!n00bb_cache_native_provider(cache, key, &object)
                || !n00bb_native_dependencies_validate(object.dependencies,
                    object.dependencies_bytes, object.object,
                    object.object_bytes, format)) {
                complete = false;
                continue;
            }
            native_object_record_t candidate;
            record_init(&candidate, CORE_STRING_STATIC(""));
            bool valid = manifest_decode(&candidate, object.dependencies,
                                         object.dependencies_bytes);
            for (size_t i = 0; valid && i < candidate.exports.len; i++)
                if (core_dict_contains(&report->providers,
                                       &candidate.exports.data[i]))
                    valid = false;
            record_release(&candidate);
            if (!valid) {
                complete = false;
                continue;
            }
            core_dict_put(&seen, (const void *)(uintptr_t)key, 1);
            core_list_push(*adopted, object);
            if (report->verbose)
                fprintf(stderr, "PROFILE native-provider-adopt %.*s %016llx\n",
                    (int)object.module.u8_bytes, object.module.data,
                    (unsigned long long)key);
            n00bb_native_dependencies_note(report, object.module, key,
                object.object, object.object_bytes, format, nullptr);
            n00bb_native_dependencies_use_stored(report, key,
                object.dependencies, object.dependencies_bytes);
        }
    }
    core_dict_free(&seen);
    return complete;
}

static void
seed_symbol(n00bb_native_dependencies_t *report, core_string_t name,
            uint8_t *reached, core_list_t(size_t) *work)
{
    bool found = false;
    uintptr_t provider = (uintptr_t)core_dict_get(&report->providers, &name,
                                                  &found);
    if (!found || !provider) return;
    size_t index = (size_t)provider - 1;
    if (index >= report->records.len || reached[index]) return;
    reached[index] = 1;
    core_list_push(*work, index);
}

static void
finish_closure(n00bb_native_dependencies_t *report)
{
    uint8_t *reached = core_alloc_array(uint8_t, report->records.len);
    core_list_t(size_t) work = core_list_new(size_t);
    seed_symbol(report, CORE_STRING_STATIC("__n00bb_main"), reached, &work);
    for (size_t i = 0; i < n00bb_runtime_native_root_count; i++) {
        const char *alias = n00bb_runtime_native_roots[i].c_alias;
        if (alias) seed_symbol(report, core_string_borrow(alias, strlen(alias)),
                               reached, &work);
    }
    for (size_t i = 0; i < n00bb_native_root_registered_count(); i++) {
        const char *alias = n00bb_native_root_registered_at(i)->c_alias;
        if (alias) seed_symbol(report, core_string_borrow(alias, strlen(alias)),
                               reached, &work);
    }
    for (size_t at = 0; at < work.len; at++) {
        native_object_record_t *record = &report->records.data[work.data[at]];
        for (size_t i = 0; i < record->references.len; i++)
            seed_symbol(report, record->references.data[i], reached, &work);
    }
    size_t objects = 0;
    for (size_t i = 0; i < report->records.len; i++) {
        if (!reached[i]) continue;
        objects++;
        if (report->verbose)
            fprintf(stderr, "PROFILE native-adopt %.*s\n",
                (int)report->records.data[i].owner.u8_bytes,
                report->records.data[i].owner.data);
    }
    if (report->verbose)
        fprintf(stderr, "PROFILE native-closure objects=%zu\n", objects);
    core_list_free(work);
    core_free(reached);
}

void
n00bb_native_dependencies_finish(n00bb_native_dependencies_t *report)
{
    if (!report || report->finished) return;
    report->finished = true;
    for (size_t i = 0; i < report->records.len; i++) {
        native_object_record_t *record = &report->records.data[i];
        for (size_t n = 0; n < record->references.len; n++) {
            core_string_t name = record->references.data[n];
            if (!qualified_symbol(name)
                || core_dict_contains(&report->providers, &name)) continue;
            report->missing++;
            if (report->verbose)
                fprintf(stderr, "PROFILE native-missing %.*s %.*s\n",
                        (int)record->owner.u8_bytes, record->owner.data,
                        (int)name.u8_bytes, name.data);
        }
    }
    finish_closure(report);
    if (report->verbose)
        fprintf(stderr, "PROFILE native-dependencies objects=%zu definitions=%zu "
            "references=%zu missing=%zu duplicates=%zu\n", report->records.len,
            report->definitions, report->references, report->missing,
            report->duplicates);
}
