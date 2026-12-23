import json
import statistics
import sys
from pathlib import Path

main, pixels, old, new = sys.argv[1:]
main = json.loads(Path(main).read_text())
pixels = json.loads(Path(pixels).read_text())
sha = "0d6977c5077e142e0a794aeb354554828f4fe375b44de560cc3bc5a7efd7b898"
assert main["gamelong.gif"]["sha256"] == pixels["gamelong.gif"]["sha256"] == sha
assert main["gamelong.gif"]["frames"] == pixels["gamelong.gif"]["frames"] == 800
assert pixels["gamelong.gif"]["info_same"]
assert len(set(pixels["gamelong.gif"]["play"]["all"].values())) == 1

for name, data in main.items():
    assert data["info_same"]
    series = data["cold_end"]
    assert len(set(series["all"].values())) == 1
    assert len(series["runs"]) == 9
    pairs = []
    for pair in series["runs"]:
        a, b = pair[old], pair[new]
        assert a[0] == b[0] == series["all"][old]
        assert len(a[1]) == len(b[1]) == 1
        old_ms, new_ms = a[2] + a[1][0], b[2] + b[1][0]
        ratio = new_ms / old_ms
        pairs.append(ratio)
        print(f"{name} {'/'.join(pair)} {old_ms:.3f} {new_ms:.3f} ms {ratio:.5f}x "
              f"private {a[4]/2**20:.2f} {b[4]/2**20:.2f} MiB")
    print(f"{name}: median paired ratio {statistics.median(pairs):.5f}")
