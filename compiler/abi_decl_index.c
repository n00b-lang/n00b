#include "abi_decl_index.h"

#include <limits.h>

#include "lib/alloc.h"
#include "lib/indexed_table.h"
#include "lib/list.h"
#include "signature_typevars.h"

typedef parse_scope_t *abi_scope_ptr_t;
core_list_decl(abi_scope_ptr_t);

struct n00bb_abi_decl_index_t {
    core_indexed_table_t *scopes;
    core_indexed_table_t *symbols;
    uint32_t module_scope_index;
    const parse_scope_t *extern_scope;
};

static core_hash_value_t
pointer_hash(void *value)
{
    return (core_hash_value_t)(uintptr_t)value;
}

static bool
pointer_equal(const void *left, const void *right)
{
    return left == right;
}

static bool
add_scope_chain(n00bb_abi_decl_index_t *index, parse_scope_t *scope)
{
    core_list_t(abi_scope_ptr_t) chain = {0};
    bool module_found = false;
    for (parse_scope_t *cursor = scope; cursor; cursor = cursor->parent) {
        core_list_push(chain, cursor);
        if (core_string_eq(cursor->scope_tag,
                           CORE_STRING_STATIC("module"))) {
            module_found = true;
            break;
        }
    }
    if (module_found)
        for (size_t i = chain.len; i; i--)
            if (!core_indexed_table_intern(index->scopes,
                    chain.data[i - 1], chain.data[i - 1], nullptr)) {
                module_found = false;
                break;
            }
    core_list_free(chain);
    return module_found;
}

bool
n00bb_abi_decl_generated_symbol(const parse_sym_entry_t *symbol)
{
    return parse_sym_binding(symbol,
            CORE_STRING_STATIC("n00bb.generated-value-method"))
        || parse_sym_binding(symbol,
            CORE_STRING_STATIC("n00bb.generated-extern"))
        || parse_sym_binding(symbol,
            CORE_STRING_STATIC("n00bb.generated-literal"));
}

bool
n00bb_abi_decl_owned_symbol(const parse_sym_entry_t *symbol)
{
    bool generated = n00bb_abi_decl_generated_symbol(symbol);
    return !(symbol->is_synthetic && !generated) && !symbol->binding_origin
        && symbol->kind != PARSE_SYM_MODULE
        && (symbol->decl_node || symbol->definition_count || generated);
}

n00bb_abi_decl_index_t *
n00bb_abi_decl_index_new(const parse_symtab_t *symbols)
{
    if (!symbols) return nullptr;
    n00bb_abi_decl_index_t *index = core_alloc(n00bb_abi_decl_index_t);
    index->scopes = core_indexed_table_new(1, UINT32_MAX,
                                            pointer_hash, pointer_equal);
    index->symbols = core_indexed_table_new(1, UINT32_MAX,
                                             pointer_hash, pointer_equal);
    if (!index->scopes || !index->symbols) {
        n00bb_abi_decl_index_free(index);
        return nullptr;
    }
    parse_scope_t *module = nullptr;
    for (parse_scope_t *scope = symbols->all_scopes; scope;
         scope = scope->all_next)
        if (core_string_eq(scope->scope_tag, CORE_STRING_STATIC("module"))
            && (!module || (scope->lexical_scope == scope
                && module->lexical_scope != module))) module = scope;
    if (module) {
        const core_indexed_entry_t *module_entry =
            core_indexed_table_intern(index->scopes, module, module, nullptr);
        if (!module_entry) {
            n00bb_abi_decl_index_free(index);
            return nullptr;
        }
        index->module_scope_index = module_entry->index;
    }
    for (parse_scope_t *scope = symbols->all_scopes; scope;
         scope = scope->all_next) {
        for (parse_sym_entry_t *symbol = scope->first_in_scope; symbol;
             symbol = symbol->next_in_scope) {
            if (!n00bb_abi_decl_owned_symbol(symbol)) continue;
            bool external = parse_sym_binding(symbol,
                CORE_STRING_STATIC("n00bb.generated-extern")) != nullptr;
            if (external && index->module_scope_index
                && symbol->scope == scope && !scope->parent
                && (!index->extern_scope || index->extern_scope == scope)) {
                index->extern_scope = scope;
                if (core_indexed_table_intern(index->symbols, symbol,
                                              symbol, nullptr)) continue;
            }
            parse_scope_t *body = (symbol->kind == PARSE_SYM_FUNCTION
                || (symbol->kind == PARSE_SYM_TYPEDEF
                    && parse_sym_binding(symbol, N00BB_SIGNATURE_TYPEVARS_KEY)))
                && symbol->decl_node
                ? parse_tree_scope(symbol->decl_node) : nullptr;
            if (symbol->scope != scope || !add_scope_chain(index, scope)
                || (body && !add_scope_chain(index, body))
                || !core_indexed_table_intern(index->symbols, symbol,
                                               symbol, nullptr)) {
                n00bb_abi_decl_index_free(index);
                return nullptr;
            }
        }
    }
    return index;
}

void
n00bb_abi_decl_index_free(n00bb_abi_decl_index_t *index)
{
    if (!index) return;
    core_indexed_table_free(index->symbols);
    core_indexed_table_free(index->scopes);
    core_free(index);
}

size_t
n00bb_abi_decl_scope_count(const n00bb_abi_decl_index_t *index)
{
    return index ? core_indexed_table_len(index->scopes) : 0;
}

size_t
n00bb_abi_decl_symbol_count(const n00bb_abi_decl_index_t *index)
{
    return index ? core_indexed_table_len(index->symbols) : 0;
}

uint32_t
n00bb_abi_decl_module_scope_index(const n00bb_abi_decl_index_t *index)
{
    return index ? index->module_scope_index : 0;
}

parse_scope_t *
n00bb_abi_decl_scope_at(const n00bb_abi_decl_index_t *index,
                         uint32_t row)
{
    const core_indexed_entry_t *entry = index
        ? core_indexed_table_at(index->scopes, row) : nullptr;
    return entry ? entry->value : nullptr;
}

parse_sym_entry_t *
n00bb_abi_decl_symbol_at(const n00bb_abi_decl_index_t *index,
                          uint32_t row)
{
    const core_indexed_entry_t *entry = index
        ? core_indexed_table_at(index->symbols, row) : nullptr;
    return entry ? entry->value : nullptr;
}

bool
n00bb_abi_decl_find_scope(const n00bb_abi_decl_index_t *index,
                           const parse_scope_t *scope, uint32_t *out)
{
    if (!index || !scope || !out) return false;
    if (scope == index->extern_scope) {
        *out = index->module_scope_index;
        return true;
    }
    const core_indexed_entry_t *entry = core_indexed_table_find(
        index->scopes, scope);
    if (!entry) return false;
    *out = entry->index;
    return true;
}

bool
n00bb_abi_decl_find_symbol(const n00bb_abi_decl_index_t *index,
                            const parse_sym_entry_t *symbol, uint32_t *out)
{
    if (!index || !symbol || !out) return false;
    const core_indexed_entry_t *entry = core_indexed_table_find(
        index->symbols, symbol);
    if (!entry) return false;
    *out = entry->index;
    return true;
}
