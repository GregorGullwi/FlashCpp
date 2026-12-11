"""Check supported/deferred production requests and capture structural traces."""
import argparse
import pathlib
import re
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[2]
BASELINE = ROOT / "tests/migration_counters/canonical_adapter_baseline.tsv"

TRACE_PATTERN = re.compile(
    r"(?:(?:\d+,\d+,[0-3],\d+,\d+)/)*(?:0,\d+,0,0,0|8,0,0,0,\d+|11,0,0,0,\d+|12,0,0,0,\d+)"
)
STRUCTURAL_VALUE_TRACE_PATTERN = re.compile(r"2[567],")


def flatten_structural_trace(trace):
    """Drop the balanced subobject parentheses of a structural value trace."""
    depth = 0
    flattened = []
    for character in trace:
        if character == "(":
            depth += 1
        elif character == ")":
            depth -= 1
            if depth < 0:
                return None
        else:
            flattened.append(character)
    if depth != 0:
        return None
    return "".join(flattened)


def is_valid_trace(trace):
    if TRACE_PATTERN.fullmatch(trace):
        return True
    # A structural value request nests its member values in parentheses. Its
    # flattened node sequence must still be a type chain ending in a concrete
    # type node, so numeric TypeIds cannot leak into a structural trace.
    if not STRUCTURAL_VALUE_TRACE_PATTERN.match(trace):
        return False
    flattened = flatten_structural_trace(trace)
    return flattened is not None and TRACE_PATTERN.fullmatch(flattened) is not None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True)
    options = parser.parse_args()
    compiler = pathlib.Path(options.compiler).resolve()
    output = ROOT / "x64/canonical-adapter-traces"
    output.mkdir(parents=True, exist_ok=True)
    for row in BASELINE.read_text().splitlines():
        if not row or row.startswith("#"):
            continue
        source, supported, deferred = row.split("\t")
        name = pathlib.Path(source).stem
        result = subprocess.run([str(compiler), source, "-o", str(output / (name + ".obj")),
                                 "--perf-stats", "--log-level=Types:trace"],
                                cwd=ROOT, capture_output=True, text=True)
        log = re.sub(r"\x1b\[[0-9;]*m", "", result.stdout + result.stderr)
        (output / (name + ".log")).write_text(log)
        if result.returncode != 0:
            raise RuntimeError(f"{source}: compiler exited {result.returncode}")
        counts = []
        for label in ("Canonical", "Unmigrated"):
            match = re.search(label + r" declarator requests: (\d+)", log)
            if not match:
                raise RuntimeError(f"{source}: missing {label} counter")
            counts.append(int(match.group(1)))
        if counts[0] < int(supported) or counts[1] > int(deferred):
            raise RuntimeError(f"{source}: supported/deferred {counts}, baseline {supported}/{deferred}")
        traces = re.findall(r"canonical-request-v2 ([^\r\n]+)", log)
        if not traces:
            raise RuntimeError(f"{source}: no production structural trace")
        for trace in traces:
            if not is_valid_trace(trace):
                raise RuntimeError(f"{source}: malformed structural request {trace}")
        if not any(re.search(r"(?:^|/)5,0,0,", trace) for trace in traces):
            raise RuntimeError(f"{source}: no canonical array request")
        if not any(re.search(r"(?:^|/)6,0,", trace) for trace in traces):
            raise RuntimeError(f"{source}: no canonical function request")
        if not any(re.search(r"(?:^|/)8,0,0,", trace) for trace in traces):
            raise RuntimeError(f"{source}: no canonical record request")
        if not any(re.search(r"(?:^|/)11,0,0,", trace) for trace in traces):
            raise RuntimeError(f"{source}: no canonical enum request")
        for nominal_kind, label in (("8", "record"), ("11", "enum")):
            if not any(re.search(
                    rf"(?:^|/)5,0,0,1,2/(?:1,0,1,0,0/)?{nominal_kind},0,0,0,", trace)
                    for trace in traces):
                raise RuntimeError(f"{source}: no complete canonical {label}-array request")
        (output / (name + ".trace")).write_text("\n".join(traces) + "\n")
        print(f"{source}: supported={counts[0]} deferred={counts[1]} traces={len(traces)}")


if __name__ == "__main__":
    main()
