"""Synthetic files shared by the original stores and the Pion comparison."""
import datetime as dt
import json
import os
from pathlib import Path

GIB = 1 << 30
KEEP_FREE = 10 * GIB
BASE = dt.datetime(2024, 1, 1, tzinfo=dt.timezone.utc)


def stamp(seconds):
    return (BASE + dt.timedelta(seconds=seconds)).isoformat().replace("+00:00", "Z")


def row(name, start=0, ms=1000, size=16, folder="a", sidecar="ok"):
    return name, start, ms, size, folder, sidecar


def write_rows(root, rows):
    for name, start, ms, size, directory, sidecar in rows:
        file = root / directory / (name + ".mp4")
        with file.open("wb") as stream:
            stream.truncate(size)
        if sidecar == "missing":
            continue
        payload = {"durationMs": ms, "width": 640, "height": 480, "fps": 60,
                   "startUtc": stamp(start) if isinstance(start, int) else start}
        file.with_suffix(".json").write_text(
            "{" if sidecar == "bad" else json.dumps(payload), encoding="utf-8")
        for ext in (".levels", ".input", ".thumbs"):
            file.with_suffix(ext).touch()


def cases(work, platform):
    fixtures = []
    expected = {}

    def add(name, rows=(), *, mode="expire", scan=(), removed=(), attempts=None, before=None,
            free=-1, maximum=0, keep=0.0, tight=False, vanish=None, block=False,
            folders=("a",), tied=(), temp=False):
        root = work / name
        for folder in folders:
            (root / folder).mkdir(parents=True)
        write_rows(root, rows)
        if temp:
            for filename in ("partial.recording", "unfinished.mp4.writing"):
                (root / "a" / filename).touch()
        if block and os.name != "nt":
            if os.geteuid() == 0:
                raise RuntimeError("Deletion-failure fixtures require a non-root user")
            (root / "a").chmod(0o500)
        fixtures.append(dict(name=name, root=str(root), folders=folders, mode=mode,
                             before=before or stamp(2), free=free, max=maximum, keep=keep,
                             vanish=vanish, block=block, repeat=0))
        expected[name] = dict(scan=scan, removed=removed, tight=tight, attempts=attempts,
                              tied=tied, temp=temp)

    add("empty")
    add("single-expires", [row("x")], scan=["x"], removed=["x"])
    add("cutoff", [row("old"), row("equal", 1), row("new", 2)],
        scan=["old", "equal", "new"], removed=["old"])
    add("submillisecond", [row("below", 0, 999.9998), row("equal"), row("above", 0, 1000.0002)],
        scan=["below", "equal", "above"], tied=["below", "equal", "above"],
        before=stamp(1), removed=["below"])
    add("rollback", [row("first", 8), row("second", 0)],
        scan=["second", "first"], removed=["second"])
    add("multiple-buffers-expire", [row("old"), row("live", 3, folder="b")],
        folders=("a", "b"), scan=["old", "live"], removed=["old"])
    fallback = "20240101-000000-000-fallback"
    add("sidecars-and-temporary", [row("broken", sidecar="bad"), row("missing", sidecar="missing"),
        row("no-timestamp", "invalid"), row(fallback, "invalid"), row("live", 3)],
        mode="scan", scan=[fallback, "live"], temp=True)
    add("file-disappeared", [row("lost"), row("live", 3)], scan=["live"], vanish="lost")
    scan = ["zero", "negative", "live"] if platform == "windows" else ["live"]
    add("nonpositive-duration", [row("zero", 0, 0), row("negative", 1, -1), row("live", 3)],
        scan=scan, removed=scan[:-1])
    add("expiry-delete-failure", [row("locked")], scan=["locked"], block=True, attempts=["locked"])

    three = [row("old"), row("middle", 3), row("new", 6)]
    ids = ["old", "middle", "new"]
    add("unknown-disk", three, mode="limit", scan=ids, attempts=[])
    add("exactly-10gib", three, mode="limit", free=KEEP_FREE, scan=ids, attempts=[])
    add("above-10gib", three, mode="limit", free=KEEP_FREE + 1, scan=ids, attempts=[])
    add("below-10gib", three, mode="limit", free=KEEP_FREE - 1,
        scan=ids, attempts=["old"], removed=["old"], tight=True)
    add("low-disk-delete-failure", three, mode="limit", free=KEEP_FREE - 1, scan=ids,
        attempts=["old", "middle"], tight=True, block=True)
    add("low-disk-keeps-last", three, mode="limit", free=0, scan=ids,
        attempts=["old", "middle"], removed=["old", "middle"], tight=True)
    add("single-low-disk", [row("one")], mode="limit", free=0, scan=["one"], attempts=[], tight=True)
    add("empty-low-disk", mode="limit", free=0, attempts=[], tight=True)
    add("large-file", [row("old", size=5 * GIB), row("middle", 3), row("new", 6)],
        mode="limit", free=6 * GIB, scan=ids, attempts=["old"], removed=["old"], tight=True)
    add("same-start", [row("left"), row("right"), row("last", 3)],
        scan=["left", "right", "last"], tied=["left", "right"],
        mode="limit", free=KEEP_FREE - 1, attempts="first", removed="first", tight=True)

    if platform == "windows":
        cross = [row("old"), row("middle", 2, folder="b"), row("zero", 3, 0),
                 row("negative", 4, -100), row("new", 6, 1500, folder="b")]
        add("recorded-overshoot", cross, mode="recorded", keep=2000, folders=("a", "b"),
            scan=["old", "middle", "zero", "negative", "new"], removed=["old"])
        add("recorded-exact-budget", cross, mode="recorded", keep=2500, folders=("a", "b"),
            scan=["old", "middle", "zero", "negative", "new"], removed=["old"])
        add("recorded-zero-keep", cross, mode="recorded", keep=0, folders=("a", "b"),
            scan=["old", "middle", "zero", "negative", "new"], removed=["old", "middle", "zero", "negative"])
        add("recorded-budget-too-large", cross, mode="recorded", keep=5000,
            folders=("a", "b"), scan=["old", "middle", "zero", "negative", "new"])
    else:
        add("capacity-with-unknown-disk", three, mode="limit", maximum=32, scan=ids,
            attempts=["old"], removed=["old"])
        add("capacity-continues-after-free-recovers", three, mode="limit", maximum=16, free=KEEP_FREE - 1,
            scan=ids, attempts=["old", "middle"], removed=["old", "middle"], tight=True)
        add("capacity-keeps-last", [row("one")], mode="limit", maximum=1, scan=["one"], attempts=[])

    return fixtures, expected


def benchmark(work, count, repeat):
    folder = work / "a"
    folder.mkdir(parents=True)
    for i in range(count):
        stem = folder / f"segment-{i:05}"
        stem.with_suffix(".mp4").touch()
        stem.with_suffix(".json").write_text(json.dumps({"durationMs": 100, "startUtc": stamp(i)}),
                                            encoding="utf-8")
    return [dict(name=f"bench-{count}", root=str(work), folders=["a"], mode="bench",
                 before=stamp(count // 2), repeat=repeat, free=-1, max=0, keep=0, vanish=None, block=False)]
