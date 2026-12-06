#!/bin/sh
set -eu

compiler=$1
src=$2
shift 2
tmp=$(mktemp -d)
if [ "${N00B_KEEP_TEST_TMP:-0}" = 1 ]; then
    printf 'wrapping artifacts: %s\n' "$tmp"
else
    trap 'rm -rf "$tmp"' EXIT HUP INT TERM
fi
if [ "$#" -eq 0 ]; then
    export N00B_CACHE="$tmp/cache"
else
    export N00B_CACHE="${N00B_CACHE:-$src/build/wrapping-case-cache}"
fi
export N00B_DIAGNOSTICS=terse
export N00B_DIAGNOSTIC_CODES=true

valid="$src/tests/programs/wrapping/declarations.n"
if [ "$#" -eq 0 ] && ! "$compiler" check "$valid" >"$tmp/out" 2>"$tmp/err"; then
    cat "$tmp/err" >&2
    exit 1
fi

reject() {
    program=$1
    shift
    for message do
        printf '%s\t%s\n' "$program" "$message" >>"$tmp/rejections.tsv"
    done
}

runtime() {
    printf '%s\n' "$1" >>"$tmp/runtime.txt"
}

runtime declarations
runtime pool_domains
runtime pool_retirement
runtime pool_handle
runtime pool_storage_handoff
runtime storage_typed
runtime shadow_allocator
runtime storage_array_request
runtime storage_release
runtime storage_release_detour
runtime stack_object_roots
reject storage_release_detour_helper_escape 'cannot be consumed here'
reject storage_release_detour_escape 'cannot be consumed here'
reject storage_release_detour_consumed 'after it may have been consumed'
reject storage_release_detour_skipped 'a release token must be disposed through its captured provider on every return'
reject storage_release_detour_branch 'a release token must be disposed through its captured provider on every return'
reject storage_release_detour_helper 'a release token must be disposed through its captured provider on every return'
reject storage_release_detour_alloc 'must never have effect `allocates`'
reject storage_release_detour_fail 'declares no failure type'
reject storage_release_detour_twice 'next can be invoked at most once on an execution path'
runtime storage_route
runtime storage_lifecycle
reject storage_initialize_read 'a constructor receiver may be read only after forwarding initialization'
reject storage_initialize_escape 'a wrapped operation may expose an unwrapped alias'
reject storage_finalize_alloc 'must never have effect `allocates`'
reject storage_finalize_fail 'declares no failure type'
reject storage_initialize_skipped 'an initialization handler must forward exactly once on every return'
reject storage_initialize_twice 'next can be invoked at most once on an execution path'
reject storage_initialize_branch 'an initialization handler must forward exactly once on every return'
printf '%s\t%s\n' storage_route_wrong_request 'description.ticket == request.ticket' >>"$tmp/runtime_failures.tsv"
reject storage_preallocation_self 'allocation handlers have no self or wrapper fields'
reject storage_preallocation_field 'allocation handlers have no self or wrapper fields'
reject storage_required_missing 'required wrapper clause 1 has no reachable matching operation'
reject storage_invalid_target 'storage targets are allocate, initialize, finalize, and release'
reject storage_enum_literal_invalid 'has no field `missing`'
reject storage_func_allocate 'storage allocation and release are call targets'
printf '%s\t%s\n' storage_release_cycle 'requirement `progress` failed' >>"$tmp/runtime_failures.tsv"
reject storage_release_allocate 'must never have effect `allocates`'
reject storage_release_fail 'expected `nil`, found `string`'
runtime storage_consume_paths
runtime storage_private_helper
reject storage_private_fields 'is private to module'
reject storage_wrong_type 'but `wrong` returns `uint`'
reject storage_consumed_alias 'after it may have been consumed'
reject storage_consumed_loop 'after it may have been consumed'
reject storage_consumed_forward 'after it may have been consumed'
runtime storage_wrapped_calls
printf '%s\t%s\n' storage_repeated_block '__atomic_compare_exchange(ref block.used, false, true)' >>"$tmp/runtime_failures.tsv"
printf '%s\t%s\n' storage_wrong_request 'description.ticket == request.ticket' >>"$tmp/runtime_failures.tsv"
runtime pool_gc_runtime
runtime pool_cleanup
runtime config_services
runtime owned_declarations
runtime owned_array_route
runtime owned_object_route
reject owned_finalize_alloc 'must never have effect `allocates`'
reject owned_finalize_fail 'declares no failure type'
runtime owned_record_route
runtime owned_dict_construction
runtime pool_wrapper
runtime pool_wrapper_configured
runtime pool_binding_reuse
runtime pool_lock_outer
runtime pool_lock_inner
reject config_hook_rebind 'tuples are immutable'
reject config_handler_rebind 'tuples are immutable'
reject pool_cleanup_allocate 'must never have effect `allocates`'
runtime internal_calls
runtime internal_scopes
runtime internal_scope_override
runtime internal_contracts
runtime internal_callbacks
runtime internal_guards
runtime internal_guard_composed
runtime internal_effects
runtime effect_origins
runtime marked_sink
runtime validation_adapters
runtime invariants
reject invariant_callback_alias 'may expose an unwrapped alias'
reject invariant_impure 'impure'
printf '%s\t%s\n' invariant_success_failure 'data invariant failed on successful exit' >>"$tmp/runtime_failures.tsv"
printf '%s\t%s\n' invariant_callback_failure 'data invariant failed on entry' >>"$tmp/runtime_failures.tsv"
printf '%s\t%s\n' invariant_typed_failure 'data invariant failed on entry' >>"$tmp/runtime_failures.tsv"
reject marked_sink_function 'requires an ordinary call-site predicate'
reject marked_sink_parameter 'needs a parameter of the selected target'
reject marked_sink_unknown 'is not a mark'
reject marked_sink_clean 'no reachable matching operation'
runtime marked_sink_mutable
reject marked_sink_mutable_changed 'may carry `Untrusted`'
reject marked_sink_changed_handler 'may carry `Untrusted`'
reject marked_sink_modified_handler 'may carry `Untrusted`'
reject effect_origin_checks 'is not a declared or intrinsic source of effect `output`'
reject effect_origin_checks 'is a declared or intrinsic source of effect `output`'
runtime internal_io
runtime internal_threads
reject internal_stored_alias "callable provenance is mixed or unknown"
reject internal_opaque "opaque callback coverage cannot be proved"
reject internal_mixed "callable provenance is mixed or unknown"
reject internal_required_missing "required wrapper clause 1 has no reachable matching operation"
runtime guard_plan
runtime guard_rw
runtime guard_entry
runtime guard_coordination
runtime guard_defaults
runtime lock_dict
runtime lock_concurrency
runtime lock_callbacks
runtime lock_snapshot
runtime guard_upgrade
reject guard_optional_recipe 'an automatic resource request cannot depend on an optional'
printf '%s\t%s\n' guard_acquisition_failure 'automatic rollback verified' >>"$tmp/runtime_failures.tsv"
printf '%s\t%s\n' guard_order_failure 'nested resource acquisition violates the resource ordering' >>"$tmp/runtime_failures.tsv"
reject lock_heap_escape 'a wrapped operation may expose an unwrapped alias'
reject lock_replaced_parent 'a wrapped operation may expose an unwrapped alias'
reject guard_impure 'an automatic resource request must be non-failing'
reject guard_not_request 'a clause-level with expression must produce a Resource_Request'
reject lock_interior_ref 'a wrapped operation may expose an unwrapped alias'
reject lock_cursor 'a wrapped operation may expose an unwrapped alias'
reject lock_slice 'a wrapped operation may expose an unwrapped alias'
reject lock_view 'a wrapped operation may expose an unwrapped alias'
reject lock_field_read 'direct field access through a resource-enforcing wrapper'
reject lock_field_write 'direct field access through a resource-enforcing wrapper'

reject invalid_declarations \
    'each configuration or lifecycle hook only once' \
    'a wrapper field cannot shadow self, next, or config' \
    'a wrapper field needs an explicit type' \
    "only the implicit 'Inner type parameter" \
    'scope is valid only on wrap call' \
    'on is valid only on wrap func' \
    'a wrap clause needs a target or a where predicate' \
    'a descriptor cannot shadow self, next, or config' \
    'a target binding shadows wrapper state or a reserved handler binding' \
    'a target binding cannot declare a default argument' \
    'wrapper scope must be body, implementation, or execution' \
    'wrapper configuration parameters need explicit types' \
    'wrapper configuration parameter names must be distinct' \
    'retained wrapper configuration requires in or consume parameters' \
    'a wrapper field conflicts with compiler-owned inner storage' \
    'wrapper target binding names must be distinct' \
    'a descriptor cannot shadow a wrapper field' \
    'wrapper configuration does not accept variadic parameters' \
    'cannot find trait'
reject handlers_readonly_global 'cannot write through constant'
reject handlers_untyped_local 'cannot infer the type of `missing`'
reject handlers_private_global_access 'is private to module'
reject descriptors_use_after 'after it may have been consumed'
runtime descriptors_views_owned
reject descriptors_owned_borrowed 'only a whole variable or a temporary value can be consumed'
reject descriptors_owned_caller_after 'after it may have been consumed'
reject descriptors_owned_caller_view_after 'after it may have been consumed'
reject descriptors_owned_helper_twice 'after it may have been consumed'
reject descriptors_owned_helper_after 'after it may have been consumed'
reject descriptors_owned_alias 'after it may have been consumed'
reject descriptors_owned_nested_after 'after it may have been consumed'
reject descriptors_owned_input 'only a whole variable or a temporary value can be consumed'
reject descriptors_owned_view_escape 'a wrapper argument view may escape its handler lifetime'
reject descriptors_owned_slot_escape 'a wrapper argument view may escape its handler lifetime'
reject descriptors_owned_self_alias 'a wrapped operation may expose an unwrapped alias'
reject descriptors_owned_view_write 'cannot write through a read-only'
reject descriptors_views_direct_view_write 'cannot write through a read-only'
reject descriptors_owned_retry 'after it may have been consumed'
reject descriptors_owned_container 'only a whole variable or a temporary value can be consumed'
reject descriptors_views_out_partial 'a wrapper handler does not initialize its out argument on every return'
reject descriptors_views_out_wrong_slot 'a wrapper handler does not initialize its out argument on every return'
reject descriptors_views_out_read 'a wrapper out argument may be read before initialization'
reject descriptors_views_forward_after 'after it may have been consumed'
reject descriptors_views_forward_twice 'after it may have been consumed'
reject descriptors_views_mutable_after 'after it may have been consumed'
reject descriptors_views_mutable_twice 'after it may have been consumed'
reject descriptors_views_use_after 'after it may have been consumed'
reject descriptors_views_saved_after 'after it may have been consumed'
reject descriptors_views_escape 'a wrapper argument view may escape its handler lifetime'
reject descriptors_views_storage 'wrapper argument storage is accessible only through typed indexing'
reject descriptors_views_view_write 'may write memory reachable from a read-only'
reject descriptors_views_replace_input 'only out and modify argument slots can be assigned'
reject descriptors_bad_index 'descriptor argument index is outside the selected signature'
reject descriptors_escape 'a wrapper descriptor cannot be copied, returned, or rebound'
reject descriptors_bad_property 'a wrapper descriptor exposes args, symbol, signature, and site'
reject handlers_trait_view 'may write memory reachable from view parameter'
runtime handlers_constraints
reject handlers_constraints_trait 'does not implement `Has_Length`'
reject handlers_constraints_exclusion 'underlying exclusion requirement'
reject handlers_constraints_method 'underlying method requirement'
reject handlers_constraints_union 'it is not one of `(int | string)`'
reject handlers_generic_arguments_view 'may write memory reachable from view parameter'
reject handlers_generic_arguments_borrowed 'cannot be passed to a `consume` parameter'
reject handlers_generic_arguments_required 'required wrapper clause 1 has no reachable matching operation'
reject handlers_generic_arguments_alias 'a wrapped operation may expose an unwrapped alias'
reject handlers_generic_caller_alias 'a wrapped operation may expose an unwrapped alias'
reject handlers_trait_false 'required wrapper clause 1 has no reachable matching operation'
reject matching_required_missing 'required wrapper clause 1 has no reachable matching operation'
reject matching_required_unreachable 'required wrapper clause 1 has no reachable matching operation'
reject matching_required_false 'required wrapper clause 1 has no reachable matching operation'
reject matching_required_filter 'required wrapper clause 1 has no reachable matching operation'
reject calls_borrowed 'cannot be passed to a `consume` parameter'
reject calls_plain_borrowed 'cannot be passed to a `consume` parameter'
reject calls_multiple 'operations with multiple wrapped participants are not implemented yet'
reject handlers_view_contract 'may write memory reachable from view parameter'
reject handlers_consume_use_after 'after it may have been consumed'
reject handlers_consume_rebind 'owning binding has been replaced'
reject handlers_retry 'next can be invoked at most once'
reject handlers_publishes_inner 'a wrapped operation may expose an unwrapped alias'
reject handlers_default_alias 'a wrapped operation may expose an unwrapped alias'
reject handlers_generic_alias 'a wrapped operation may expose an unwrapped alias'
reject handlers_generic_default_alias 'a wrapped operation may expose an unwrapped alias'
reject handlers_failure_alias 'a wrapped operation may expose an unwrapped alias'
reject handlers_stored_alias 'a wrapped operation may expose an unwrapped alias'
reject construction_generic_requirement 'required wrapper field `value` has an incompatible type'
reject config_projection_escape 'wrapper configuration storage is accessible only to the compiler'
reject config_storage_conflict 'the __wrap_ field prefix is reserved for compiler storage'
reject requirement_storage_conflict 'a required field conflicts with wrapper state or a reserved binding'
reject handlers_overlap 'multiple wrapper clauses match this operation'
reject handlers_duplicate 'next can be invoked at most once'
reject handlers_loop 'next can be invoked at most once'
reject handlers_escape 'next may only be invoked directly'
reject handlers_bad_return 'does not convert to'
runtime construction_pending
runtime lifecycle
runtime lifecycle_gc
runtime lifecycle_effects
runtime wrapper_example
reject lifecycle_alloc 'must never have effect `allocates`'
reject lifecycle_composed_alloc 'must never have effect `allocates`'
reject lifecycle_fail 'declares no failure type'
reject lifecycle_manual 'a wrapper finalizer must be declared with a finalize hook'
reject lifecycle_projection 'wrapper lifecycle storage is accessible only to the compiler'
reject lifecycle_selector 'required wrapper clause 1 has no reachable matching operation'
printf '%s\t%s\n' lifecycle_reentry 'during or after finalization' >>"$tmp/runtime_failures.tsv"
reject config_on_plain 'with wrappers requires a wrapped construction'

if [ "$#" -eq 0 ]; then
    "$compiler" fmt --output "$tmp/roundtrip.n" "$valid" >"$tmp/fmt.out" 2>"$tmp/fmt.err" || {
        cat "$tmp/fmt.err" >&2
        exit 1
    }
    "$compiler" check "$tmp/roundtrip.n" >"$tmp/roundtrip.out" 2>"$tmp/roundtrip.err" || {
        cat "$tmp/roundtrip.err" >&2
        exit 1
    }

fi

reject arity 'takes 1 type argument'
reject value_base 'wrapper bases must be object types'
reject field_conflict 'exposed wrapper field'
reject projection_escape 'wrapper inner storage is accessible only to the compiler'
reject constructor_alias 'wrapper construction may retain an unwrapped alias'
reject nonzero_state 'a nonzero wrapper field needs an initialization hook'
reject literal_attach 'wrapped values must be freshly constructed with new'

mkdir -p "$tmp/modules"
cp "$src/tests/programs/wrapping/modules/"*.n "$tmp/modules/"
runtime construction

reject cast_attach 'no conversion is defined between them'
reject hook_missing_state 'a nonzero wrapper field needs an initialization hook'
reject hook_early_state 'a wrapper field may be read before initialization'
reject hook_partial_state 'is not assigned on every path to this return'
reject nonzero_nested_state 'a nonzero wrapper field needs an initialization hook'
reject hook_before_self 'cannot find `self` in this scope'
reject hook_publishes_inner 'wrapper construction may retain an unwrapped alias'
for program in hooks hook_owned_state hook_branch_state constructor_modes constructor_consume; do
    runtime "$program"
done

reject required_missing 'no accessible required field `tag`'
reject required_type 'required wrapper field `tag` has an incompatible type'
reject required_duplicate 'wrapper field requirements must have distinct names'
reject required_unknown_type 'cannot find type `MissingType`'
reject required_conflict 'required field conflicts with wrapper state or a reserved binding'
reject config_borrowed_consume 'cannot be passed to a `consume` parameter'
reject constructor_borrowed_consume 'cannot be passed to a `consume` parameter'
reject constructor_unowned_consume 'cannot be passed to a `consume` parameter'
reject constructor_borrowed_alias 'cannot be passed to a `consume` parameter'
reject constructor_use_after_consume 'after it may have been consumed'
reject constructor_alias_use_after 'after it may have been consumed'
reject constructor_field_consume 'only a whole variable or a temporary value can be consumed'
reject constructor_global_consume 'cannot be consumed here'
reject constructor_retained_alias 'cannot be consumed here'
reject constructor_output_alias 'is passed to more than one `out` or `modify` parameter'

reject config_missing 'missing required wrapper configuration argument'
reject config_unknown 'unknown wrapper configuration argument'
reject config_duplicate 'duplicate wrapper configuration argument'
reject config_type 'but this argument is `string`'
reject config_pack_count 'one configuration pack per wrapper layer'
reject private_projection 'accessible only from that layer'
reject forwarding_alias 'a wrapped operation may expose an unwrapped alias'
reject forwarding_borrowed 'cannot be passed to a `consume` parameter'
reject forwarding_global 'cannot be consumed here'
reject forwarding_partial 'only a whole variable or a temporary value can be consumed'
reject forwarding_use_after 'after it may have been consumed'
reject forwarding_output_alias 'is passed to more than one `out` or `modify` parameter'
reject forwarding_trait_multi 'does not implement'
reject constructor_default_self 'a wrapped constructor default cannot depend on the unallocated self'
reject constraint_missing 'does not implement required trait'
reject constraint_type_only 'does not implement required trait'
reject constraint_exclusion 'excluded by the wrapper constraints'
reject constraint_method 'does not satisfy required method'
for program in handlers_generic_arguments descriptors_views descriptors_views_consume descriptors_views_modify construction_generic construction_generic_modes handlers_generic handlers_generic_defaults handlers_defaults handlers_default_modes handlers_default_participant handlers_default_failure descriptors_metadata descriptors_metadata_nested descriptors_metadata_overloads descriptors_indexed descriptors_participant descriptors_outputs descriptors_consume descriptors_shadow descriptors_failure descriptors_unused handlers_trait handlers_introduced_defaults handlers_user_effect handlers_recursive handlers_callback handlers_introduced calls_ordinary calls_participant calls_keywords calls_overloads calls_consume calls_outputs calls_nested matching_required matching_required_unused matching_required_unconstructed matching_required_nested handlers_consume handlers_outputs handlers_original_arguments handlers_filters handlers_effects handlers_composed handlers_aliases handlers_named handlers_nested handlers_private_globals handlers_replace handlers_failure handlers_branch forwarding forwarding_inferred forwarding_index forwarding_defaults forwarding_generic forwarding_trait forwarding_associated forwarding_consume forwarding_outputs forwarding_failure constructor_default_consume constructor_defaults constructor_default_modes constructor_default_self_supplied constraints constraint_associated hook_constraints configuration config_empty config_strings required_fields required_private_local required_recursive; do
    runtime "$program"
done
if [ "$#" -gt 0 ]; then
    python3 "$src/tests/wrapping_cases.py" "$compiler" "$src" "$tmp" "$@"
    exit
fi

cache_provider() {
(
    cd "$tmp/modules"
    cat > targets.n <<'TARGETS'
import wrapper_warmup
import target_qualified
import target_alias
import target_brought
TARGETS
    N00B_CACHE_LOG="$tmp/warmup.cache" "$compiler" build --output "$tmp/targets" targets.n >"$tmp/targets.out" 2>"$tmp/targets.err" || {
        cat "$tmp/targets.err" >&2
        exit 1
    }
    "$tmp/targets"
    grep -F 'store scc wrapper_provider' "$tmp/warmup.cache" >/dev/null || {
        echo 'wrapper provider was not cached' >&2
        cat "$tmp/warmup.cache" >&2
        exit 1
    }
    for program in target_private target_unknown; do
        if "$compiler" check "$program.n" >"$tmp/$program.out" 2>"$tmp/$program.err"; then
            echo "unexpectedly accepted $program" >&2
            exit 1
        fi
        grep -F 'does not resolve to a visible function in its definition scope' "$tmp/$program.err" >/dev/null || {
            cat "$tmp/$program.err" >&2
            exit 1
        }
    done
    for pass in first second; do
        N00B_CACHE_LOG="$tmp/consumer.cache" "$compiler" build --explain-wrappers --output "$tmp/consumer-$pass" wrapper_consumer.n >"$tmp/consumer-$pass.explain" 2>"$tmp/consumer.err" || {
            cat "$tmp/consumer.err" >&2
            exit 1
        }
        "$tmp/consumer-$pass"
    done
    diff -u "$tmp/consumer-first.explain" "$tmp/consumer-second.explain"
    grep -F 'required clause 1: matched' "$tmp/consumer-first.explain" >/dev/null
    grep -F 'operation storage.initialize' "$tmp/consumer-first.explain" >/dev/null
    grep -F 'operation storage.release' "$tmp/consumer-first.explain" >/dev/null
    grep -F 'operation storage.finalize' "$tmp/consumer-first.explain" >/dev/null
    grep -F 'clause 1 required: selected' "$tmp/consumer-first.explain" >/dev/null
    if "$compiler" check wrapper_required_missing.n >"$tmp/required.out" 2>"$tmp/required.err"; then
        echo 'a cached required wrapper accepted an application with no matching call' >&2
        exit 1
    fi
    grep -F 'required wrapper clause 1 has no reachable matching operation' "$tmp/required.err" >/dev/null || {
        cat "$tmp/required.err" >&2
        exit 1
    }
    grep -F 'reuse scc generic_construction_provider' "$tmp/consumer.cache" >/dev/null || {
        echo 'generic-operation provider was not restored from cache' >&2
        cat "$tmp/consumer.cache" >&2
        exit 1
    }
    grep -F 'reuse scc argument_helpers_provider' "$tmp/consumer.cache" >/dev/null || {
        echo 'argument-view helper provider was not restored from cache' >&2
        cat "$tmp/consumer.cache" >&2
        exit 1
    }
    grep -F 'reuse scc stateful_callback_provider' "$tmp/consumer.cache" >/dev/null || {
        echo 'stateful callback provider was not restored from cache' >&2
        cat "$tmp/consumer.cache" >&2
        exit 1
    }
    grep -F 'reuse scc wrapper_provider' "$tmp/consumer.cache" >/dev/null || {
        echo 'wrapper provider was not restored from cache' >&2
        cat "$tmp/consumer.cache" >&2
        exit 1
    }
)

"$compiler" check --explain-wrappers "$src/tests/programs/wrapping/handlers_composed.n" >"$tmp/composed.explain" 2>"$tmp/composed.err" || {
    cat "$tmp/composed.err" >&2
    exit 1
}
for evidence in 'wrapper Watch[Cache[Item]]' 'entry order: Watch[Cache[Item]] -> Cache[Item]' 'introduced self roles: reads=false writes=true' 'self before: reads=true writes=true' 'clause 1: selected; where may_write'; do
    grep -F "$evidence" "$tmp/composed.explain" >/dev/null || {
        echo "missing wrapping explanation: $evidence" >&2
        cat "$tmp/composed.explain" >&2
        exit 1
    }
done
"$compiler" check --explain-wrappers "$src/tests/programs/wrapping/handlers_filters.n" >"$tmp/filters.explain" 2>"$tmp/filters.err" || {
    cat "$tmp/filters.err" >&2
    exit 1
}
grep -F 'excluded: signature/mode/result filter' "$tmp/filters.explain" >/dev/null
}

cache_library() {
(
    cd "$tmp/modules"
    "$compiler" library --emit-interface "$tmp/generic-provider.n00bi" --output "$tmp/generic-provider.n00bm" generic_construction_provider.n >"$tmp/interface-library.out" 2>"$tmp/interface-library.err" || {
        cat "$tmp/interface-library.err" >&2
        exit 1
    }
)
(
    unset N00B_PATH
    export N00B_CACHE="$tmp/interface-cache"
    mkdir -p "$tmp/interface-app"
    cp "$tmp/modules/generic_construction_consumer.n" "$tmp/interface-app/main.n"
    cp "$tmp/modules/guard_consumer.n" "$tmp/interface-app/guard_consumer.n"
    cp "$tmp/modules/internal_consumer.n" "$tmp/interface-app/internal_consumer.n"
    cd "$tmp/interface-app"
    for pass in first second; do
        mode=
        if [ "$pass" = second ]; then mode=--release; fi
        "$compiler" build $mode --link-interface "$tmp/generic-provider.n00bi" --explain-wrappers --output "$tmp/interface-$pass" main.n >"$tmp/interface-$pass.explain" 2>"$tmp/interface-$pass.err" || {
            cat "$tmp/interface-$pass.err" >&2
            exit 1
        }
        "$tmp/interface-$pass"
    done
    diff -u "$tmp/interface-first.explain" "$tmp/interface-second.explain"
    grep -F 'required clause 1: matched' "$tmp/interface-first.explain" >/dev/null
    grep -F 'operation storage.initialize' "$tmp/interface-first.explain" >/dev/null
    grep -F 'operation storage.finalize' "$tmp/interface-first.explain" >/dev/null
    for operation in field alias; do
        printf 'import guard_provider
let value = guard_provider.make_guarded(cast[uint] 1)
' > protected.n
        if [ "$operation" = field ]; then
            printf '_ = value.value
' >> protected.n
            message='direct field access through a resource-enforcing wrapper'
        else
            printf '_ = value.guard_alias()
' >> protected.n
            message='a wrapped operation may expose an unwrapped alias'
        fi
        if "$compiler" check --link-interface "$tmp/generic-provider.n00bi" protected.n >"$tmp/interface-protected-$operation.out" 2>"$tmp/interface-protected-$operation.err"; then
            echo 'a library wrapper lost its protected access rules' >&2
            exit 1
        fi
        grep -F "$message" "$tmp/interface-protected-$operation.err" >/dev/null || {
            cat "$tmp/interface-protected-$operation.err" >&2
            exit 1
        }
    done
    for violation in allocate fail; do
        python3 - "$src/tests/programs/wrapping/storage_release_$violation.n" "release_$violation.n" "$violation" <<'RELEASE_CHECK'
from pathlib import Path
import sys
text = Path(sys.argv[1]).read_text()
if sys.argv[3] == "allocate":
    text = "import pool_context_provider\n" + text.replace(
        "sys.gc.los.with_release", "pool_context_provider.capture")
Path(sys.argv[2]).write_text(text)
RELEASE_CHECK
        if "$compiler" check --link-interface "$tmp/generic-provider.n00bi" "release_$violation.n" >"$tmp/interface-release-$violation.out" 2>"$tmp/interface-release-$violation.err"; then
            echo 'a library provider accepted an invalid release contract' >&2
            exit 1
        fi
        if [ "$violation" = allocate ]; then
            message='must never have effect `allocates`'
        else
            message='expected `nil`, found `string`'
        fi
        grep -F "$message" "$tmp/interface-release-$violation.err" >/dev/null || {
            cat "$tmp/interface-release-$violation.err" >&2
            exit 1
        }
    done
    cat > missing.n <<'MISSING'
import generic_construction_provider
let unused = generic_construction_provider.make(cast[uint] 3)
MISSING
    if "$compiler" check --link-interface "$tmp/generic-provider.n00bi" missing.n >"$tmp/interface-missing.out" 2>"$tmp/interface-missing.err"; then
        echo 'a library generic application without its required operation was accepted' >&2
        exit 1
    fi
    grep -F 'required wrapper clause 1 has no reachable matching operation' "$tmp/interface-missing.err" >/dev/null || {
        cat "$tmp/interface-missing.err" >&2
        exit 1
    }
    cat > invalid.n <<'INVALID'
import generic_construction_provider
object Wrong { number: string }
func len(self: Wrong) -> uint { return 0 }
var absent: generic_construction_provider.Checked[Wrong]? = nil
INVALID
    if "$compiler" check --link-interface "$tmp/generic-provider.n00bi" invalid.n >"$tmp/interface-invalid.out" 2>"$tmp/interface-invalid.err"; then
        echo 'a library wrapper lost its required field type' >&2
        exit 1
    fi
    grep -F 'required wrapper field `number` has an incompatible type' "$tmp/interface-invalid.err" >/dev/null || {
        cat "$tmp/interface-invalid.err" >&2
        exit 1
    }
    cat > invalid_view.n <<'INVALID_VIEW'
import argument_helpers_provider
func bad(consume args) -> uint { args[0].value = 9; return args[1].value }
wrapper Bad { wrap func argument_helpers_provider.view_take as c { return bad(c.args) } }
func run() {
 let wrapped = new[Bad[argument_helpers_provider.Item]]()
 let held = new[argument_helpers_provider.Owned]()
 _ = wrapped.view_take(held)
}
run()
INVALID_VIEW
    if "$compiler" check --link-interface "$tmp/generic-provider.n00bi" invalid_view.n >"$tmp/interface-view.out" 2>"$tmp/interface-view.err"; then
        echo 'a library operation lost its readonly argument-slot mode' >&2
        exit 1
    fi
    grep -F 'cannot write through a read-only' "$tmp/interface-view.err" >/dev/null || {
        cat "$tmp/interface-view.err" >&2
        exit 1
    }
    cat > invalid_bounds.n <<'INVALID_BOUNDS'
import generic_construction_provider
let wrapped = generic_construction_provider.make(cast[uint] 3)
_ = wrapped.get()
_ = wrapped.size(cast[uint] 7)
INVALID_BOUNDS
    if "$compiler" check --link-interface "$tmp/generic-provider.n00bi" invalid_bounds.n >"$tmp/interface-bounds.out" 2>"$tmp/interface-bounds.err"; then
        echo 'a library wrapper lost its operation requirements' >&2
        exit 1
    fi
    grep -F 'does not implement `Has_Length`' "$tmp/interface-bounds.err" >/dev/null || {
        cat "$tmp/interface-bounds.err" >&2
        exit 1
    }
)

}

cache_construction() {
(
    cd "$tmp/modules"
    if "$compiler" check state_private.n >"$tmp/state-private.out" 2>"$tmp/state-private.err"; then
        echo 'private wrapper state became accessible across modules' >&2
        exit 1
    fi
    grep -F 'private to module' "$tmp/state-private.err" >/dev/null
    for program in state_required_missing state_required_private; do
        if "$compiler" check "$program.n" >"$tmp/$program.out" 2>"$tmp/$program.err"; then
            echo "invalid cached wrapper field requirement was accepted: $program" >&2
            exit 1
        fi
        grep -F 'no accessible required field' "$tmp/$program.err" >/dev/null || {
            cat "$tmp/$program.err" >&2
            exit 1
        }
    done
    python3 - <<'CHANGE'
from pathlib import Path
provider = Path('state_provider.n')
provider.write_text(provider.read_text().replace('extra = 2', 'extra = 3'))
consumer = Path('state_consumer.n')
consumer.write_text(consumer.read_text().replace('x.seen == 9', 'x.seen == 10').replace('y.seen == 6', 'y.seen == 7'))
CHANGE
    N00B_CACHE_LOG="$tmp/state-edited.cache" "$compiler" build --output "$tmp/state-edited" state_consumer.n >"$tmp/state-edited.out" 2>"$tmp/state-edited.err" || {
        cat "$tmp/state-edited.err" >&2
        exit 1
    }
    "$tmp/state-edited"
    grep -F 'store scc state_provider' "$tmp/state-edited.cache" >/dev/null
    mkdir -p "$tmp/state-clean-cache"
    cp -R "$tmp/dependency-cache/." "$tmp/state-clean-cache/"
    N00B_CACHE="$tmp/state-clean-cache" "$compiler" build --output "$tmp/state-clean" state_consumer.n >"$tmp/state-clean.out" 2>"$tmp/state-clean.err" || {
        cat "$tmp/state-clean.err" >&2
        exit 1
    }
    "$tmp/state-clean"
)

(
    cd "$tmp/modules"
    if "$compiler" check bounds_invalid.n >"$tmp/bounds-invalid.out" 2>"$tmp/bounds-invalid.err"; then
        echo 'invalid associated-type bound was accepted from cache' >&2
        exit 1
    fi
    grep -F 'does not satisfy required method' "$tmp/bounds-invalid.err" >/dev/null || {
        cat "$tmp/bounds-invalid.err" >&2
        exit 1
    }
)
}

cache_forwarding() {
(
    cd "$tmp/modules"
    python3 - <<'CHANGE'
from pathlib import Path
provider = Path('defaults_provider.n')
provider.write_text(provider.read_text().replace('return 42', 'return 43'))
consumer = Path('defaults_consumer.n')
consumer.write_text(consumer.read_text().replace('last() == 42', 'last() == 43'))
CHANGE
    N00B_CACHE_LOG="$tmp/defaults-edited.cache" "$compiler" build --output "$tmp/defaults-edited" defaults_consumer.n >"$tmp/defaults-edited.out" 2>"$tmp/defaults-edited.err" || {
        cat "$tmp/defaults-edited.err" >&2
        exit 1
    }
    "$tmp/defaults-edited"
    grep -F 'store scc defaults_provider' "$tmp/defaults-edited.cache" >/dev/null
)

(
    cd "$tmp/modules"
    if "$compiler" check forward_private.n >"$tmp/forward-private.out" 2>"$tmp/forward-private.err"; then
        echo 'a private operation became accessible through forwarding' >&2
        exit 1
    fi
    grep -F 'private to its defining module' "$tmp/forward-private.err" >/dev/null
)
}

cache_state_baseline() {
(
    cd "$tmp/modules"
    cat > state_warmups.n <<'WARMUPS'
import state_warmup
import defaults_warmup
import forward_warmup
WARMUPS
    N00B_CACHE_LOG="$tmp/state-warmups.cache" "$compiler" build --output "$tmp/state-warmups" state_warmups.n >"$tmp/state-warmups.out" 2>"$tmp/state-warmups.err" || {
        cat "$tmp/state-warmups.err" >&2
        exit 1
    }
    for module in state_provider defaults_provider forward_provider; do
        grep -F "store scc $module" "$tmp/state-warmups.cache" >/dev/null
    done
    cat > state_consumers.n <<'CONSUMERS'
import state_consumer
import bounds_consumer
import defaults_consumer
import forward_consumer
CONSUMERS
    for pass in first second; do
        N00B_CACHE_LOG="$tmp/state-baseline.cache" "$compiler" build --output "$tmp/state-baseline" state_consumers.n >"$tmp/state-baseline.out" 2>"$tmp/state-baseline.err" || {
            cat "$tmp/state-baseline.err" >&2
            exit 1
        }
        "$tmp/state-baseline"
    done
    for module in state_provider bounds_provider defaults_provider forward_provider; do
        grep -F "reuse scc $module" "$tmp/state-baseline.cache" >/dev/null
    done
)
}

cache_state() {
    cache_state_baseline
    cache_construction
    cache_forwarding
}

mkdir -p "$tmp/dependency-cache" "$tmp/interface-cache"
cp -R "$tmp/cache/." "$tmp/dependency-cache/"
cp -R "$tmp/dependency-cache/." "$tmp/interface-cache/"

cache_provider >"$tmp/provider.log" 2>&1 &
provider_pid=$!
cache_library >"$tmp/library.log" 2>&1 &
library_pid=$!
sh "$src/tests/wrapping_interception_cache.sh" "$compiler" "$src" "$tmp/cache" "$tmp/dependency-cache" >"$tmp/invalidation.log" 2>&1 &
invalidation_pid=$!
python3 "$src/tests/wrapping_cases.py" "$compiler" "$src" "$tmp" >"$tmp/cases.log" 2>&1 &
cases_pid=$!

failed=0
if wait "$provider_pid"; then
    cat "$tmp/provider.log"
else
    echo 'wrapping test section failed: provider' >&2
    cat "$tmp/provider.log" >&2
    failed=1
fi
cache_state >"$tmp/construction.log" 2>&1 &
construction_pid=$!
for job in "library:$library_pid" "construction:$construction_pid" "invalidation:$invalidation_pid" "cases:$cases_pid"; do
    section=${job%%:*}
    child=${job#*:}
    if wait "$child"; then
        cat "$tmp/$section.log"
    else
        echo "wrapping test section failed: $section" >&2
        cat "$tmp/$section.log" >&2
        failed=1
    fi
done
exit "$failed"
