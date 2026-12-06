#!/usr/bin/env python3
import os
import hashlib
import tempfile
from pathlib import Path
import subprocess
import sys
import time

GROUPS = [
 ['storage_preallocation_self', 'storage_preallocation_field', 'storage_required_missing',
  'storage_invalid_target', 'storage_func_allocate'],
 ['guard_optional_recipe', 'lock_heap_escape', 'lock_replaced_parent', 'guard_impure', 'guard_not_request', 'lock_interior_ref', 'lock_cursor', 'lock_slice', 'lock_view', 'lock_field_read', 'lock_field_write'],
 ['lifecycle_alloc', 'lifecycle_composed_alloc', 'lifecycle_fail', 'lifecycle_manual', 'lifecycle_projection'],
 ['constraint_missing', 'constraint_type_only', 'constraint_exclusion', 'constraint_method',
  'construction_generic_requirement', 'config_projection_escape', 'config_storage_conflict',
  'requirement_storage_conflict', 'handlers_readonly_global', 'handlers_private_global_access'],
 ['handlers_publishes_inner', 'handlers_default_alias', 'handlers_generic_alias',
  'handlers_generic_default_alias', 'handlers_failure_alias', 'handlers_stored_alias',
  'hook_publishes_inner', 'constructor_alias', 'forwarding_alias',
  'descriptors_views_escape', 'hook_early_state',
  'descriptors_owned_view_escape', 'descriptors_owned_slot_escape', 'descriptors_owned_self_alias'],
 ['descriptors_views_forward_after', 'descriptors_views_forward_twice',
  'descriptors_use_after', 'descriptors_views_use_after', 'descriptors_views_saved_after',
  'handlers_consume_use_after', 'constructor_use_after_consume',
  'constructor_alias_use_after', 'constructor_retained_alias', 'forwarding_use_after',
  'descriptors_owned_caller_after', 'descriptors_owned_caller_view_after',
  'descriptors_owned_helper_twice', 'descriptors_owned_helper_after',
  'descriptors_owned_alias', 'descriptors_owned_nested_after', 'descriptors_owned_retry'],
 ['handlers_trait_false', 'matching_required_missing', 'matching_required_unreachable',
  'matching_required_false', 'matching_required_filter'],
 ['handlers_view_contract', 'handlers_trait_view', 'descriptors_views_view_write',
  'descriptors_owned_view_write', 'descriptors_views_direct_view_write'],
 ['descriptors_views_out_partial', 'descriptors_views_out_wrong_slot', 'descriptors_views_out_read'],
 ['descriptors_views_use_after', 'descriptors_views_saved_after', 'descriptors_views_escape', 'descriptors_views_storage', 'descriptors_views_view_write'],
 ['invalid_declarations',
  'arity',
  'value_base',
  'field_conflict',
  'projection_escape',
  'required_missing',
  'required_type',
  'required_duplicate',
  'required_conflict'],
 ['hook_before_self', 'required_unknown_type'],
 ['calls_borrowed',
  'calls_plain_borrowed',
  'calls_multiple',
  'config_on_plain',
  'nonzero_state',
  'literal_attach',
  'cast_attach',
  'hook_missing_state',
  'hook_partial_state',
  'nonzero_nested_state',
  'config_borrowed_consume',
  'constructor_borrowed_consume',
  'constructor_unowned_consume',
  'constructor_field_consume',
  'constructor_global_consume',
  'constructor_output_alias',
  'config_missing',
  'config_unknown',
  'config_duplicate',
  'config_type',
  'config_pack_count',
  'private_projection',
  'forwarding_borrowed',
  'forwarding_global',
  'forwarding_partial',
  'forwarding_output_alias',
  'forwarding_trait_multi',
  'constructor_default_self']]

compiler, source, temporary, *requested = sys.argv[1:]
source = Path(source) / "tests/programs/wrapping"
temporary = Path(temporary)
cases = {}
for line in (temporary / "rejections.tsv").read_text().splitlines():
    name, message = line.split("\t", 1)
    cases.setdefault(name, []).append(message)
programs = (temporary / "runtime.txt").read_text().splitlines()
failures_file = temporary / "runtime_failures.tsv"
failures = dict(line.split("\t", 1) for line in failures_file.read_text().splitlines()) if failures_file.exists() else {}
if requested:
    unknown = set(requested) - set(cases) - set(programs) - set(failures)
    if unknown:
        raise SystemExit("unknown wrapping cases: " + ", ".join(sorted(unknown)))
    cases = {name: messages for name, messages in cases.items() if name in requested}
    programs = [name for name in programs if name in requested]
    failures = {name: message for name, message in failures.items() if name in requested}
environment = dict(os.environ, N00B_PATH=str(source))
checks = 0
started = time.monotonic()


def check(program, label):
    global checks
    checks += 1
    result = subprocess.run([compiler, "check", str(program)], env=environment,
                            capture_output=True, text=True)
    (temporary / (label + ".err")).write_text(result.stderr)
    if result.returncode not in (0, 1) or "internal compiler error" in result.stderr:
        sys.stderr.write(result.stderr)
        raise SystemExit("compiler failure in " + label)
    return result


def diagnostic_lines(text, name):
    return "\n".join(line for line in text.splitlines()
                     if ("/" + name + ".n:") in line.replace("\\", "/")
                     or line.startswith(name + ".n:"))


pending = dict(cases)
for index, group in enumerate([*GROUPS, list(cases)]):
    group = [name for name in group if name in pending]
    attempt = 0
    while group:
        label = "reject_group_%d_%d" % (index, attempt)
        driver = temporary / (label + ".n")
        driver.write_text("".join("import " + name + "\n" for name in group))
        result = check(driver, label)
        remaining = []
        for name in group:
            lines = diagnostic_lines(result.stderr, name)
            if result.returncode == 1 and ": error " in lines and all(message in lines for message in pending[name]):
                del pending[name]
            else:
                remaining.append(name)
        if len(remaining) == len(group):
            break
        group = remaining
        attempt += 1

def reject(item):
    name, messages = item
    result = check(source / (name + ".n"), name)
    if result.returncode == 0:
        raise SystemExit("unexpectedly accepted " + name)
    for message in messages:
        if message not in result.stderr:
            sys.stderr.write(result.stderr)
            raise SystemExit("missing diagnostic for " + name + ": " + message)

for item in pending.items():
    reject(item)
batched = programs
driver = temporary / "runtime_cases.n"
contents = "".join("import " + name + "\n" for name in batched)
if requested and programs:
    identity = hashlib.sha256(contents.encode()).hexdigest()[:20]
    directory = Path(os.environ["N00B_CACHE"]) / "focused" / identity
    directory.mkdir(parents=True, exist_ok=True)
    driver = directory / "runtime_cases.n"
    if not driver.exists() or driver.read_text() != contents:
        with tempfile.NamedTemporaryFile(mode="w", dir=directory, delete=False) as saved:
            saved.write(contents)
        os.replace(saved.name, driver)
else:
    driver.write_text(contents)


def run(program, label, expected_failure=None):
    binary = temporary / label
    result = subprocess.run([compiler, "build", "--output", str(binary), str(program)],
                            env=environment, capture_output=True, text=True)
    (temporary / (label + ".err")).write_text(result.stderr)
    if result.returncode:
        sys.stderr.write(result.stderr)
        raise SystemExit("could not build %s (compiler exit %d)" % (label, result.returncode))
    for line in result.stderr.splitlines():
        if "descriptors_views_modify.n:" in line and "changes nothing" in line:
            raise SystemExit("argument-view write was classified as having no effect: " + line)
    result = subprocess.run([str(binary)], capture_output=True, text=True)
    (temporary / (label + ".run.err")).write_text(result.stderr)
    if expected_failure:
        if result.returncode != 101 or expected_failure not in result.stderr:
            sys.stderr.write(result.stderr)
            raise SystemExit("missing runtime guard in " + label)
        return
    if result.returncode or result.stdout:
        sys.stdout.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise SystemExit("runtime failure in " + label)


if programs:
    run(driver, "runtime_batch")
for name, message in failures.items():
    run(source / (name + ".n"), name, expected_failure=message)
print("wrapping cases: %d rejections in %d checks; %d runtime programs in %s; %.2fs" %
      (len(cases), checks, len(programs), "one build" if programs else "no builds",
       time.monotonic() - started))
if failures:
    print("wrapping runtime guards: %d passed" % len(failures))
