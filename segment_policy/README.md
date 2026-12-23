# Segment retention policy

This standalone Pion package computes deletion candidates from a host snapshot. Each candidate carries the directory and the original zero-based snapshot index. Use that index to resolve the host's segment and sidecars. The host owns listing, ordering, clock conversion, free-space measurement, file operations and cache updates.

## Policy

- `expired` selects every segment whose end is strictly before the cutoff. Pass UTC ticks for Windows, or use `swift_date_key` on the Swift `Date.timeIntervalSinceReferenceDate` values for both ends and cutoff. A segment exactly at the cutoff survives. An expired final segment can be selected.
- `windows_recorded` reserves cumulative recorded time starting from the newest segment in the host's globally sorted snapshot. Negative durations contribute zero. A segment that brings the total to or above the budget survives, and a zero budget retains the final segment.
- `low_disk` plans against the host-provided free-space threshold. Pass a negative free-space reading for unknown space. `mac_limits` also checks a positive maximum total size. Both trim modes retain the final segment and expose the initial low-disk signal.
- Begin a trim with a fresh snapshot. Call `next_trim` to get a candidate, attempt it in the host, then call `record_trim` once with the result. Keep the snapshot fixed until the trim completes. A failed deletion advances the cursor without changing the byte counts. Segment sizes and their sum must fit in a nonnegative signed 64-bit integer.

## Verification

Run from the repository root with the Pion revision used by ScreenReplay. The parity runner also runs the independent tests.

```sh
pionc test segment_policy
pionc test --release segment_policy
python3 segment_policy/parity/run.py mac --bench
python3 segment_policy/parity/run.py windows --bench
```

The macOS runner requires Swift 6 and builds the original `SegmentStore.swift` in a temporary SwiftPM package. It supplies deterministic free-space readings at the store's existing `AtomicFile` boundary. The C# runner requires .NET 10 on Windows or Linux. It compiles the original `SegmentStore.cs` and the recorder's free-space loop and delete function from `Program.cs`. It supplies free-space readings and records the loop's file deletion attempts. Use a regular user account for the Unix permission fixtures.

Both drivers exercise synthetic files, including broken sidecars, stale cache entries, real deletion failures and sparse files larger than 4 GiB. They compare visible IDs after operations and after reopening the stores. The runner turns each measured native snapshot and its expected policy decisions into Pion tests and runs them in both build modes.

The optional benchmark measures original native store scans with a fresh and reused cache, and compares first and repeated in-memory expiry planning on 1,000 and 10,000 segments. The native baseline materializes directory/index pairs from its snapshot. On macOS and Linux the runner also reports whole-process peak RSS. File scanning remains in the host and is timed independently of Pion. The measurements exclude host-to-Pion transfer and product integration.
