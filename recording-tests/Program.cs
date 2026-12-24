using System.Globalization;
using Replay.Recording;

// SegmentStore's recorded-time retention, on real files: each test names the segments that must still be there, with all
// their sidecars, and every other file must be gone.
var tests = new (string Name, Action<Buffers> Run)[]
{
    ("the segment that reaches the budget exactly is kept", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("a", "2", 1, 1000);
        b.Add("a", "3", 2, 1500);
        b.Prune("a", 2500, deleted: 1, kept: ["a/2", "a/3"]);
    }),
    ("one millisecond over the budget keeps one more segment", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("a", "2", 1, 1000);
        b.Add("a", "3", 2, 1500);
        b.Prune("a", 2501, deleted: 0, kept: ["a/1", "a/2", "a/3"]);
    }),
    ("segments of different lengths count by their length", b =>
    {
        b.Add("a", "1", 0, 9000);
        b.Add("a", "2", 1, 200);
        b.Add("a", "3", 2, 4000);
        b.Add("a", "4", 3, 300);
        b.Prune("a", 4400, deleted: 1, kept: ["a/2", "a/3", "a/4"]);
        b.Prune("a", 4300, deleted: 1, kept: ["a/3", "a/4"]);
    }),
    ("a zero or negative budget keeps the last segment", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("a", "2", 1, 1000);
        b.Add("a", "3", 2, 1000);
        b.Prune("a", 0, deleted: 2, kept: ["a/3"]);
        b.Prune("a", -1, deleted: 0, kept: ["a/3"]);
    }),
    ("nothing is deleted when all segments are shorter than the budget", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("a", "2", 1, 1000);
        b.Prune("a", 2001, deleted: 0, kept: ["a/1", "a/2"]);
    }),
    ("an empty folder deletes nothing", b => b.Prune("a", 0, deleted: 0, kept: [])),
    ("segments of one start time are deleted in the order the store lists them", b =>
    {
        // (enough of them that sorting the listed ones again would move them)
        for (var i = 0; i < 40; i++)
        {
            b.Add("a", i.ToString("00"), 0, 1000);
        }

        var listed = b.Listed("a");
        b.Prune("a", 15000, deleted: 25, kept: listed[25..]);
    }),
    ("a segment that cannot be deleted keeps its sidecars and is not counted", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("a", "2", 1, 1000);
        b.Add("a", "3", 2, 1000);
        using (b.Lock("a", "1"))
        {
            b.Prune("a", 1000, deleted: 1, kept: ["a/1", "a/3"]);
        }

        b.Prune("a", 1000, deleted: 1, kept: ["a/3"]);
    }),
    ("across folders the budget counts back over all of them by start time", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("b", "2", 1, 700);
        b.Add("a", "3", 2, 1000);
        b.Add("b", "4", 3, 1500);
        b.PruneAcross(2501, deleted: 1, kept: ["b/2", "a/3", "b/4"]);
        b.PruneAcross(2500, deleted: 1, kept: ["a/3", "b/4"]);
        b.PruneAcross(9000, deleted: 0, kept: ["a/3", "b/4"]);
        b.PruneAcross(0, deleted: 1, kept: ["b/4"]);
    }),
    ("across folders segments of one start time are deleted in the merged order", b =>
    {
        for (var i = 0; i < 20; i++)
        {
            b.Add("a", i.ToString("00"), 0, 1000);
            b.Add("b", i.ToString("00"), 0, 1000);
        }

        // (the merge as it has always been: the folders' own lists one after the other, sorted by start time)
        var merged = b.Stores.SelectMany(s => s.List()).ToList();
        merged.Sort((x, y) => x.StartUtc.CompareTo(y.StartUtc));
        b.PruneAcross(15000, deleted: 25, kept: merged.Skip(25).Select(b.NameOf).ToArray());
    }),
    ("across folders a segment that cannot be deleted is not counted", b =>
    {
        b.Add("a", "1", 0, 1000);
        b.Add("b", "2", 1, 1000);
        b.Add("a", "3", 2, 1000);
        using (b.Lock("b", "2"))
        {
            b.PruneAcross(1000, deleted: 1, kept: ["b/2", "a/3"]);
        }

        b.PruneAcross(1000, deleted: 1, kept: ["a/3"]);
    }),
    ("ownership predicate rejects non-segment user files and accepts timestamped segments", _ =>
    {
        if (!SegmentStore.IsOwnedBufferFile("20261224-120000-123-abcd.mp4", includeLegacyAudio: true) ||
            !SegmentStore.IsOwnedBufferFile("20261224-120000-123-abcd.json", includeLegacyAudio: true) ||
            !SegmentStore.IsOwnedBufferFile("20261224-120000-123-abcd.m4a", includeLegacyAudio: true))
        {
            throw new InvalidOperationException("owned timestamped segment files should be recognized");
        }
        foreach (var userFile in new[] { "holiday.mp4", "package.json", "meeting.m4a", "notes.txt", "20261224-bad.mp4" })
        {
            if (SegmentStore.IsOwnedBufferFile(userFile, includeLegacyAudio: true))
            {
                throw new InvalidOperationException($"non-segment user file must never be treated as owned: {userFile}");
            }
        }
    }),
    ("capacity limit prunes oldest segments across folders while keeping the newest segment", b =>
    {
        b.AddBytes("a", "1", 0, 1000, 1000);
        b.AddBytes("b", "2", 1, 1000, 1000);
        b.AddBytes("a", "3", 2, 1000, 1000);
        b.PruneLimitsAcross(maxBytes: 1500, freeBytes: 100L << 30, deleted: 2, kept: ["a/3"]);
        b.PruneLimitsAcross(maxBytes: 1, freeBytes: 100L << 30, deleted: 0, kept: ["a/3"]);
    }),
    ("a disk with exactly the reserve free is not low, and one byte less deletes one segment", b =>
    {
        b.AddThousands(3);
        b.PruneLowDisk(freeBytes: 10000, deleted: 0, tight: false, kept: ["a/1", "b/2", "a/3"]);
        b.PruneLowDisk(freeBytes: 9999, deleted: 1, tight: true, kept: ["b/2", "a/3"]);
    }),
    ("on a low disk the oldest are deleted until their bytes make up the reserve exactly", b =>
    {
        b.AddThousands(5);
        b.PruneLowDisk(freeBytes: 8000, deleted: 2, tight: true, kept: ["a/3", "b/4", "a/5"]);
        b.PruneLowDisk(freeBytes: 8999, deleted: 2, tight: true, kept: ["a/5"]);
    }),
    ("on a low disk each segment counts by its own bytes, not by its length", b =>
    {
        b.AddBytes("a", "1", 0, 9000, 10);
        b.AddBytes("b", "2", 1, 10, 700);
        b.AddBytes("a", "3", 2, 10, 290);
        b.AddBytes("b", "4", 3, 10, 1);
        b.AddBytes("a", "5", 4, 10, 1);
        b.PruneLowDisk(freeBytes: 9000, deleted: 3, tight: true, kept: ["b/4", "a/5"]);
    }),
    ("a low disk keeps the newest segment even when the reserve is not reached", b =>
    {
        b.AddThousands(3);
        b.PruneLowDisk(freeBytes: 0, deleted: 2, tight: true, kept: ["a/3"]);
        b.PruneLowDisk(freeBytes: 0, deleted: 0, tight: true, kept: ["a/3"]);
    }),
    ("free space that cannot be read is not low, and the capacity limit still applies", b =>
    {
        b.AddThousands(3);
        b.PruneLowDisk(freeBytes: -1, deleted: 0, tight: false, kept: ["a/1", "b/2", "a/3"]);
        b.PruneLowDisk(freeBytes: -1, deleted: 1, tight: false, kept: ["b/2", "a/3"], maxBytes: 2000);
    }),
    ("on a low disk a segment that cannot be deleted frees no bytes", b =>
    {
        b.AddThousands(4);
        using (b.Lock("a", "1"))
        {
            b.PruneLowDisk(freeBytes: 9000, deleted: 1, tight: true, kept: ["a/1", "a/3", "b/4"]);
        }
    }),
    ("the capacity limit and the reserve must both be met", b =>
    {
        b.AddThousands(7);
        b.PruneLowDisk(freeBytes: 9000, deleted: 2, tight: true, kept: ["a/3", "b/4", "a/5", "b/6", "a/7"], maxBytes: 5000);
        b.PruneLowDisk(freeBytes: 7000, deleted: 3, tight: true, kept: ["b/6", "a/7"], maxBytes: 4000);
    }),
    ("a low disk deletes nothing on another volume", b =>
    {
        b.AddThousands(6);
        b.PruneLowDisk(freeBytes: 9000, deleted: 1, tight: true, kept: ["a/1", "a/3", "b/4", "a/5", "b/6"], volumes: ("C:\\", "D:\\"));
        b.PruneLowDisk(freeBytes: 10000, deleted: 0, tight: false, kept: ["a/1", "a/3", "b/4", "a/5", "b/6"], volumes: ("C:\\", "D:\\"));
    }),
    ("a low disk deletes the oldest of all folders on its volume, in any case of its name", b =>
    {
        b.AddThousands(4);
        b.PruneLowDisk(freeBytes: 8000, deleted: 2, tight: true, kept: ["a/3", "b/4"], volumes: ("d:\\", "D:\\"));
    }),
    ("the capacity limit still deletes the oldest on every volume", b =>
    {
        b.AddThousands(5);
        b.PruneLowDisk(freeBytes: 10000, deleted: 3, tight: false, kept: ["b/4", "a/5"], maxBytes: 2000, volumes: ("C:\\", "D:\\"));
    }),
    ("bytes deleted on another volume for the capacity limit are not free on the low disk", b =>
    {
        b.AddThousands(6);
        b.PruneLowDisk(freeBytes: 8000, deleted: 3, tight: true, kept: ["a/3", "a/5", "b/6"], maxBytes: 5000, volumes: ("C:\\", "D:\\"));
    }),
    ("a low disk keeps the newest segment on its volume, also when a newer one is on another", b =>
    {
        b.AddThousands(5);
        b.PruneLowDisk(freeBytes: 0, deleted: 1, tight: true, kept: ["a/1", "a/3", "b/4", "a/5"], volumes: ("C:\\", "D:\\"));
        b.PruneLowDisk(freeBytes: 0, deleted: 0, tight: true, kept: ["a/1", "a/3", "b/4", "a/5"], volumes: ("C:\\", "D:\\"));
    }),
    ("the volume of a folder is its drive", _ =>
    {
        if (SegmentStore.VolumeOf(@"C:\Replay\Buffer") != @"C:\" || SegmentStore.VolumeOf(@"D:\Buffer") != @"D:\")
        {
            throw new InvalidOperationException("a folder's volume should be its drive's root");
        }
    }),
};

var failed = 0;
foreach (var (name, run) in tests)
{
    using var buffers = new Buffers();
    try
    {
        run(buffers);
        Console.WriteLine($"test recording::{name} ... ok");
    }
    catch (Exception ex)
    {
        failed++;
        Console.WriteLine($"test recording::{name} ... FAILED\n{ex}");
    }
}

Console.WriteLine($"test result: {(failed == 0 ? "ok" : "FAILED")}. {tests.Length - failed} passed; {failed} failed");
return failed == 0 ? 0 : 1;

/// Two buffer folders, a and b, in a temporary folder of their own.
internal sealed class Buffers : IDisposable
{
    private readonly string root = Directory.CreateTempSubdirectory("replay-recording-tests-").FullName;

    public Buffers()
    {
        Stores = [new SegmentStore(Directory.CreateDirectory(Path.Combine(root, "a")).FullName),
            new SegmentStore(Directory.CreateDirectory(Path.Combine(root, "b")).FullName)];
    }

    public SegmentStore[] Stores { get; }

    private SegmentStore Store(string folder) => Stores[folder == "a" ? 0 : 1];

    public void Add(string folder, string id, int startSecond, double durationMs)
    {
        var stem = Path.Combine(root, folder, id);
        var start = new DateTime(2026, 1, 1, 0, 0, 0, DateTimeKind.Utc).AddSeconds(startSecond);
        File.WriteAllText(stem + ".mp4", id);
        foreach (var ext in SegmentStore.Sidecars)
        {
            File.WriteAllText(stem + ext, "{}");
        }

        File.WriteAllText(stem + ".json", string.Create(CultureInfo.InvariantCulture,
            $$"""{"startUtc":"{{start:O}}","durationMs":{{durationMs}}}"""));
    }

    public void AddBytes(string folder, string id, int startSecond, double durationMs, int mp4Bytes)
    {
        Add(folder, id, startSecond, durationMs);
        File.WriteAllBytes(Path.Combine(root, folder, id + ".mp4"), new byte[mp4Bytes]);
    }

    public void PruneLimitsAcross(long maxBytes, long freeBytes, int deleted, string[] kept) =>
        Check(SegmentStore.PruneToLimitsAcross(Stores, Stores[1], maxBytes, () => freeBytes).Deleted, deleted, kept);

    /// Segments 1 to n of 1000 bytes, one second apart, in a and b by turns.
    public void AddThousands(int n)
    {
        for (var i = 1; i <= n; i++)
        {
            AddBytes(i % 2 == 1 ? "a" : "b", i.ToString(CultureInfo.InvariantCulture), i, 1000, 1000);
        }
    }

    /// Prunes with b as the current folder, 10000 bytes to keep free there, and no capacity limit unless one is given.
    /// a and b are on their real volume, the same for both, unless volumes are given for them.
    public void PruneLowDisk(long freeBytes, int deleted, bool tight, string[] kept, long maxBytes = 0, (string A, string B)? volumes = null)
    {
        Func<string, string?>? volumeOf = volumes is { } v ? folder => folder == Stores[0].Folder ? v.A : v.B : null;
        var result = SegmentStore.PruneToLimitsAcross(Stores, Stores[1], maxBytes, () => freeBytes, keepFreeBytes: 10000, volumeOf);
        Check(result.Deleted, deleted, kept);
        if (result.DiskTight != tight)
        {
            throw new InvalidOperationException($"disk tight {result.DiskTight}, expected {tight}");
        }
    }

    public string NameOf(Segment segment) =>
        Path.GetFileName(Path.GetDirectoryName(segment.Path)) + "/" + Path.GetFileNameWithoutExtension(segment.Path);

    public string[] Listed(string folder) => Store(folder).List().Select(NameOf).ToArray();

    public FileStream Lock(string folder, string id) =>
        new(Path.Combine(root, folder, id + ".mp4"), FileMode.Open, FileAccess.Read, FileShare.None);

    public void Prune(string folder, double keepMs, int deleted, string[] kept) =>
        Check(Store(folder).PruneRecorded(TimeSpan.FromMilliseconds(keepMs)), deleted, kept);

    public void PruneAcross(double keepMs, int deleted, string[] kept) =>
        Check(SegmentStore.PruneRecordedAcross(Stores, TimeSpan.FromMilliseconds(keepMs)), deleted, kept);

    private void Check(int count, int deleted, string[] kept)
    {
        Same("files", kept.SelectMany(name => SegmentStore.Sidecars.Append(".mp4").Select(ext => name + ext)),
            Directory.EnumerateFiles(root, "*", SearchOption.AllDirectories)
                .Select(file => Path.GetRelativePath(root, file).Replace('\\', '/')));
        Same("listed", kept, Stores.SelectMany(store => store.List()).Select(NameOf));
        if (count != deleted)
        {
            throw new InvalidOperationException($"deleted {count}, expected {deleted}");
        }
    }

    private static void Same(string what, IEnumerable<string> expected, IEnumerable<string> actual)
    {
        var want = string.Join(' ', expected.Order(StringComparer.Ordinal));
        var have = string.Join(' ', actual.Order(StringComparer.Ordinal));
        if (want != have)
        {
            throw new InvalidOperationException($"{what}: expected [{want}], have [{have}]");
        }
    }

    public void Dispose() => Directory.Delete(root, recursive: true);
}
