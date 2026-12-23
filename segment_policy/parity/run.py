#!/usr/bin/env python3
"""Compile the original stores, compare policy results, and optionally benchmark."""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

from fixtures import GIB, KEEP_FREE, benchmark, cases

HERE = Path(__file__).resolve().parent
PACKAGE = HERE.parent


def run(cmd):
    subprocess.run(cmd, check=True)


def native_command(repo, work, kind, dotnet):
    work.mkdir()
    if kind == "mac":
        source = work / "Sources" / "Parity"
        source.mkdir(parents=True)
        shutil.copyfile(HERE / "main.swift", source / "main.swift")
        shutil.copyfile(repo / "mac/Sources/ScreenReplayKit/SegmentStore.swift", source / "SegmentStore.swift")
        (work / "Package.swift").write_text(
            '// swift-tools-version: 6.0\nimport PackageDescription\n'
            'let package = Package(name: "Parity", targets: [.executableTarget(name: "Parity")])\n')
        args = ["swift", "build", "--package-path", str(work), "-c", "release"]
        run(args)
        bin_dir = subprocess.check_output([*args, "--show-bin-path"], text=True).strip()
        return [str(Path(bin_dir) / "Parity")]

    shutil.copyfile(repo / "recording/SegmentStore.cs", work / "SegmentStore.cs")
    shutil.copyfile(HERE / "Driver.cs", work / "Driver.cs")
    (work / "Parity.csproj").write_text(
        '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType>'
        '<TargetFramework>net10.0</TargetFramework><ImplicitUsings>enable</ImplicitUsings>'
        '<Nullable>enable</Nullable></PropertyGroup></Project>\n')
    writer = (repo / "recording/SegmentWriter.cs").read_text(encoding="utf-8-sig")
    temp = next(line.strip() for line in writer.splitlines() if "public const string TempExtension =" in line)
    (work / "SegmentWriter.cs").write_text(
        f"namespace Replay.Recording; internal static class SegmentWriter {{ {temp} }}\n")
    recorder = (repo / "recorder/Program.cs").read_text(encoding="utf-8-sig")
    start = recorder.index("            var sizes = segments.Select(s => s.Bytes).ToList();")
    end = recorder.index("            var stems = segments.Select(", start)
    delete_start = recorder.index("    private static bool TryDelete(string path)")
    delete_end = recorder.index("    private readonly Dictionary<string, DateTimeOffset> lastTrim", delete_start)
    (work / "RecorderLimit.cs").write_text(
        "using Replay.Recording;\nstatic class RecorderLimit {\n"
        "  public static (int Deleted, bool Tight) Apply(SegmentStore store, long available, List<string> attempts) {\n"
        "    var segments = store.List().OrderBy(s => s.StartUtc).ToList();\n"
        "    var diskTight = false;\n    var deleted = 0;\n    long DiskFree() => available;\n"
        "    bool TryDelete(string path) {\n"
        '      if (Path.GetExtension(path) != ".mp4") return RecorderLimit.TryDelete(path);\n'
        "      attempts.Add(Path.GetFileNameWithoutExtension(path));\n"
        "      if (!RecorderLimit.TryDelete(path)) return false;\n      deleted++;\n      return true;\n    }\n"
        + recorder[start:end] + "    return (deleted, diskTight);\n  }\n" + recorder[delete_start:delete_end] + "}\n")
    project = work / "Parity.csproj"
    run([dotnet, "build", str(project), "-c", "Release", "--nologo"])
    return [dotnet, str(work / "bin/Release/net10.0/Parity.dll")]


def validate(case, expected, result, kind):
    name = case["name"]
    ids = [row["id"] for row in result["rows"]]
    tied = set(expected["tied"])
    stable = [name for name in ids if name not in tied]
    want = [name for name in expected["scan"] if name not in tied]
    assert stable == want and len(ids) == len(expected["scan"]) and tied <= set(ids), (name, ids)
    removed = ids[:1] if expected["removed"] == "first" else expected["removed"]
    survivors = [identity for identity in ids if identity not in removed]
    for key in ("after", "restart"):
        actual = result[key]
        assert sorted(actual) == sorted(survivors), (name, key, actual, survivors)
        assert [item for item in actual if item not in tied] == [item for item in survivors if item not in tied]
    assert result["deleted"] == len(removed), (name, result["deleted"], removed)
    assert result["tight"] == expected["tight"], (name, result["tight"])
    attempts = expected["attempts"]
    if attempts == "first":
        attempts = ids[:1]
    if attempts is not None and case["mode"] == "limit" and kind == "windows":
        assert result["attempts"] == attempts, (name, result["attempts"], attempts)
    for row in result["rows"]:
        folder = Path(case["root"]) / row["directory"]
        for suffix in (".mp4", ".json", ".levels", ".input", ".thumbs"):
            assert (folder / (row["id"] + suffix)).exists() == (row["id"] not in removed), (name, row, suffix)
    if expected["temp"]:
        folder = Path(case["root"]) / "a"
        assert not (folder / "partial.recording").exists(), name
        assert (folder / "unfinished.mp4.writing").exists() == (kind == "windows"), name
    if name == "large-file":
        assert result["rows"][0]["bytes"] == 5 * GIB
    print(f'{kind} {name}: ordered={ids} deleted={removed} count={result["deleted"]} '
          f'tight={result["tight"]} restart={result["restart"]}', flush=True)
    return ids, removed, attempts


def double(value):
    value = float(value)
    # The fixture set deliberately uses representable finite dates and durations.
    return repr(value)


def pion_key(value, kind):
    return f"{value}L" if kind == "windows" else f"swift_date_key({double(value)})"


def generated_test(case, result, kind, ids, removed, attempts):
    name = case["name"]
    rows = ",\n    ".join(
        f'segment("{r["directory"]}", {pion_key(r["end"], kind)}, {double(r["duration"])}, {r["bytes"]}L)'
        for r in result["rows"])
    snapshot = f"  let rows : Array[Segment] = [\n    {rows}\n  ]"
    lines = [f'test "{kind} {name}" {{', snapshot]

    if case["mode"] == "limit":
        begin = f'low_disk(rows, {case["free"]}L, {KEEP_FREE}L)'
        if kind == "mac":
            begin = f'mac_limits(rows, {case["free"]}L, {KEEP_FREE}L, {case["max"]}L)'
        lines.append(f"  let mut trim = {begin}")
        space = case["free"]
        total = sum(r["bytes"] for r in result["rows"])
        for identity in attempts:
            index = ids.index(identity)
            directory = result["rows"][index]["directory"]
            success = identity in removed
            lines.extend([
                f'  check_candidate(next_trim(rows, trim), "{directory}", {index})',
                f"  trim = record_trim(rows, trim, {str(success).lower()})"])
            if success:
                size = result["rows"][index]["bytes"]
                total -= size
                if space >= 0:
                    space += size
        lines.extend([
            '  match next_trim(rows, trim) { Some(_) => panic("extra trim candidate"), None => () }',
            f'  if !(trim.free_bytes == {space}L && trim.total_bytes == {total}L) {{ panic("trim receipt") }}',
            f'  if !(trim.disk_tight == {str(result["tight"]).lower()}) {{ panic("disk tight") }}'])
    else:
        if case["mode"] == "recorded":
            operation = f'windows_recorded(rows, {double(case["keep"])})'
        elif case["mode"] == "expire":
            operation = f'expired(rows, {pion_key(result["cutoff"], kind)})'
        else:
            # Scan-only fixtures feed the host snapshot into a no-expiry policy pass.
            operation = "expired(rows, -9223372036854775808L)"
        planned = removed if attempts is None else attempts
        lines.append(f"  let planned = {operation}")
        lines.append(f'  if !(planned.length() == {len(planned)}) {{ panic("plan size") }}')
        for rank, identity in enumerate(sorted(planned, key=ids.index)):
            index = ids.index(identity)
            directory = result["rows"][index]["directory"]
            lines.append(f'  check_candidate(Some(planned[{rank}]), "{directory}", {index})')
    return "\n".join(lines + ["}"])


def read_native(cmd, work, fixtures, measure=False):
    path = work / "manifest.json"
    path.write_text(json.dumps(fixtures), encoding="utf-8")
    if measure:
        cmd = [*time_command(), *cmd]
    return json.loads(subprocess.check_output([*cmd, str(path)], text=True))


def time_command():
    if sys.platform == "darwin":
        print("Peak RSS (bytes), process wall time follows", flush=True)
        return ["/usr/bin/time", "-l"]
    if sys.platform.startswith("linux"):
        print("Peak RSS (KiB), process wall time follows", flush=True)
        return ["/usr/bin/time", "-f", "peak_rss_kib=%M elapsed_s=%e"]
    return []


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("platform", choices=["mac", "windows"])
    parser.add_argument("--pionc", default=os.environ.get("PIONC", "pionc"))
    parser.add_argument("--dotnet", default="dotnet")
    parser.add_argument("--repo", type=Path, default=PACKAGE.parent)
    parser.add_argument("--bench", action="store_true")
    args = parser.parse_args()
    print(platform.platform(), flush=True)
    with tempfile.TemporaryDirectory(prefix="segment-policy-") as temp:
        work = Path(temp)
        native = native_command(args.repo.resolve(), work / "native", args.platform, args.dotnet)
        fixtures, expected = cases(work, args.platform)
        try:
            results = read_native(native, work, fixtures)
            assert len(results) == len(fixtures)
            tests = []
            for fixture, result in zip(fixtures, results):
                assert result["name"] == fixture["name"]
                ids, removed, attempts = validate(fixture, expected[fixture["name"]], result, args.platform)
                tests.append(generated_test(fixture, result, args.platform, ids, removed, attempts))
        finally:
            for fixture in fixtures:
                if fixture["block"] and os.name != "nt":
                    (Path(fixture["root"]) / "a").chmod(0o700)

        copied = work / "pion"
        (copied / "src").mkdir(parents=True)
        shutil.copyfile(PACKAGE / "pion.toml", copied / "pion.toml")
        for source in (PACKAGE / "src").glob("*.pion"):
            shutil.copyfile(source, copied / "src" / source.name)
        (copied / "src/native_parity_test.pion").write_text("\n\n".join(tests) + "\n", encoding="utf-8")
        for flags in ([], ["--release"]):
            print(f'Pion {"release" if flags else "dev"} with {len(tests)} native fixtures', flush=True)
            run([args.pionc, "test", *flags, str(copied)])
        if args.bench:
            bench_package = work / "bench"
            (bench_package / "src").mkdir(parents=True)
            (bench_package / "pion.toml").write_text(
                '[package]\nname = "policy_bench"\nversion = "0.1.0"\n'
                '[dependencies]\nsegment_policy = { path = "../pion" }\n', encoding="utf-8")
            for count in (1000, 10000):
                repetitions = 30
                bench_cases = benchmark(work / f"bench-{count}", count, repetitions)
                print(f"{args.platform} native fresh store, warm store and in-memory plan ({count})", flush=True)
                metrics, = read_native(native, work, bench_cases, measure=True)
                assert metrics["count"] == count and metrics["planned"] == count // 2, metrics
                print(json.dumps(metrics, sort_keys=True), flush=True)
                source = (HERE / "bench.pion.in").read_text().replace("@COUNT@", str(count))
                (bench_package / "src/main.pion").write_text(source, encoding="utf-8")
                exe = work / "policy-bench"
                run([args.pionc, "build", "--release", str(bench_package), "-o", str(exe)])
                print(f"Pion in-memory plan ({count})", flush=True)
                run([*time_command(), str(exe)])


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Run parity without Python optimization")
    main()
