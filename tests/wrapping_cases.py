import os
from pathlib import Path
import subprocess
import sys

compiler, source, temporary, *requested = sys.argv[1:]
source, temporary = Path(source), Path(temporary)
environment = dict(os.environ, N00B_PATH=str(source),
                   N00B_DIAGNOSTICS="terse", N00B_DIAGNOSTIC_CODES="true")


def invoke(arguments, name, expected=0):
    result = subprocess.run(arguments, env=environment, capture_output=True, text=True)
    (temporary / (name + ".log")).write_text(result.stdout + result.stderr)
    if result.returncode != expected or "internal compiler error" in result.stderr:
        sys.stderr.write(result.stdout + result.stderr)
        raise SystemExit(f"{name}: exit {result.returncode}, expected {expected}")
    if expected == 0 and arguments[0] != compiler and result.stdout:
        raise SystemExit(name + ": unexpected standard output")
    return result.stderr


def build(program):
    binary = temporary / program
    invoke([compiler, "build", "--output", str(binary), str(source / (program + ".n"))], program)
    return str(binary)


if requested:
    driver = temporary / "selected.n"
    for name in requested:
        if not (source / (name + ".n")).is_file():
            raise SystemExit("unknown wrapper scenario: " + name)
    driver.write_text("".join("import " + name + "\n" for name in requested))
    invoke([compiler, "build", "--output", str(temporary / "selected"), str(driver)], "selected-build")
    invoke([str(temporary / "selected")], "selected-run")
    raise SystemExit(0)

invoke([build("runtime")], "runtime-run")
warnings = (temporary / "runtime.log").read_text()
for name in ["storage_unmatched", "marked_sink_clean"]:
    if not any(name + ".n:" in line and "warning N00B-N0027:" in line
               for line in warnings.splitlines()):
        raise SystemExit("missing unmatched-clause warning: " + name)
guards = build("runtime_guards")
for name, message in {
    "request": "description.ticket == request.ticket",
    "block": "__atomic_compare_exchange(ref block.used, false, true)",
    "invariant_success": "data invariant failed on successful exit",
    "invariant_callback": "data invariant failed on entry",
    "invariant_failure": "data invariant failed on entry",
    "acquisition": "automatic rollback verified",
    "order": "nested resource acquisition violates the resource ordering",
    "lifecycle": "during or after finalization",
    "cycle": "requirement `progress` failed",
}.items():
    output = invoke([guards, name], "guard-" + name, 101)
    if message not in output:
        raise SystemExit("missing runtime guard: " + message)

cases = {}
for line in (source / "rejections.tsv").read_text().splitlines():
    name, message = line.split("\t", 1)
    cases.setdefault(name, []).append(message)
isolated = ["invariant_impure", "guard_impure"]
names = [name for name in cases if name not in isolated]
batches = [names[start:start + 8] for start in range(0, len(names), 8)]
batches += [[name] for name in isolated]
for start, batch in enumerate(batches):
    output = invoke([compiler, "check", *[str(source / (name + ".n")) for name in batch]],
                    "reject-" + str(start), 1)
    for name in batch:
        lines = "\n".join(line for line in output.splitlines() if name + ".n:" in line)
        if not all(message in lines for message in cases[name]):
            sys.stderr.write(output)
            raise SystemExit("missing rejection: " + name)
print(f"wrappers: 24 runtime examples, 9 runtime guards in 2 builds, {len(cases)} rejection cases")
