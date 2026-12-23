using System.Diagnostics;
using System.Text.Json;
using Replay.Recording;

record Case(string Name, string Root, string[] Folders, string Mode, string Before,
    long Free, long Max, double Keep, string? Vanish, bool Block, int Repeat);
record Row(string Directory, string Id, long End, double Duration, long Bytes);

static class Driver
{
    static readonly JsonSerializerOptions Json = new(JsonSerializerDefaults.Web);
    static string Id(Segment s) => Path.GetFileNameWithoutExtension(s.Path);
    static string Folder(Segment s) => Path.GetFileName(Path.GetDirectoryName(s.Path))!;
    static Row Snapshot(Segment s) => new(Folder(s), Id(s), s.EndUtc.UtcTicks, s.DurationMs, s.Bytes);

    static object Run(Case c)
    {
        var stores = c.Folders.Select(d => new SegmentStore(Path.Combine(c.Root, d))).ToArray();
        List<Segment> List(SegmentStore[] items)
        {
            var rows = items.SelectMany(store => store.List()).ToList();
            if (c.Mode == "recorded") rows.Sort((a, b) => a.StartUtc.CompareTo(b.StartUtc));
            return rows;
        }

        if (c.Vanish is not null)
        {
            var file = List(stores).Single(s => Id(s) == c.Vanish).Path;
            File.Delete(file);
        }

        var before = DateTimeOffset.Parse(c.Before, System.Globalization.CultureInfo.InvariantCulture);
        var clock = Stopwatch.StartNew();
        var initial = List(stores);
        var coldScan = clock.Elapsed.TotalMilliseconds;
        if (c.Mode == "bench")
        {
            clock.Restart();
            for (var i = 0; i < c.Repeat; i++)
                if (List(stores).Count != initial.Count) throw new Exception("warm scan count");
            var warmScan = clock.Elapsed.TotalMilliseconds / c.Repeat;
            List<(string Directory, int Index)> Plan()
            {
                var selected = new List<(string, int)>();
                for (var i = 0; i < initial.Count; i++)
                    if (initial[i].EndUtc < before) selected.Add(("a", i));
                return selected;
            }
            clock.Restart();
            var cold = Plan();
            var coldPlan = clock.Elapsed.TotalMilliseconds;
            clock.Restart();
            for (var i = 0; i < c.Repeat; i++)
                if (Plan().Count != cold.Count) throw new Exception("warm plan count");
            return new { c.Name, count = initial.Count, planned = cold.Count, coldScan,
                warmScan, coldPlan, warmPlan = clock.Elapsed.TotalMilliseconds / c.Repeat };
        }

        var locked = new List<FileStream>();
        if (c.Block && OperatingSystem.IsWindows())
            foreach (var s in initial) locked.Add(File.Open(s.Path, FileMode.Open, FileAccess.Read, FileShare.Read));
        var deleted = 0;
        var tight = false;
        var attempts = new List<string>();
        try
        {
            switch (c.Mode)
            {
                case "expire":
                    deleted = stores.Sum(store => store.Prune(before));
                    break;
                case "recorded":
                    deleted = SegmentStore.PruneRecordedAcross(stores, TimeSpan.FromMilliseconds(c.Keep));
                    break;
                case "limit":
                    (deleted, tight) = RecorderLimit.Apply(stores.Single(), c.Free, attempts);
                    break;
                case "scan":
                    foreach (var store in stores) store.DeleteUnfinished();
                    break;
                default:
                    throw new ArgumentException(c.Mode);
            }
        }
        finally
        {
            foreach (var stream in locked) stream.Dispose();
        }

        var after = List(stores).Select(Id).ToArray();
        var restart = List(stores.Select(store => new SegmentStore(store.Folder)).ToArray()).Select(Id).ToArray();
        return new { c.Name, rows = initial.Select(Snapshot), cutoff = before.UtcTicks,
            deleted, tight, attempts, after, restart };
    }

    static void Main(string[] args)
    {
        var cases = JsonSerializer.Deserialize<Case[]>(File.ReadAllText(args.Single()), Json)!;
        Console.WriteLine(JsonSerializer.Serialize(cases.Select(Run).ToArray(), Json));
    }
}
