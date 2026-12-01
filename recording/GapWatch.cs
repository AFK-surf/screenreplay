using System.Diagnostics;

namespace Replay.Recording;

// Notes when the capture went 150 ms or more without a frame although the cursor moved (two of its 100 ms samples
// inside the gap differ) or input came in meanwhile:
// with the cursor captured, a moving cursor alone brings new frames, so such a gap is the capture stalling, not a
// still screen. At most one line per 5 s; the gaps folded into it are counted.
internal sealed class GapWatch
{
    private const long Quiet = 50_000_000;
    private readonly (long At, long Point)[] cursor = new (long, long)[64];
    private int cursorNext;
    private object? seenOn;
    private int seen;
    private long lastNote = long.MinValue / 2;
    private int folded;
    private long foldedLongest;

    public string? Check(object capture, (long From, long To, int Count) gap, long now, long inputHns, long? point)
    {
        if (point is { } p)
        {
            cursor[cursorNext] = (now, p);
            cursorNext = (cursorNext + 1) % cursor.Length;
        }

        var (from, to, count) = gap;
        if (!ReferenceEquals(capture, seenOn))
        {
            seenOn = capture;
            seen = count;
            return null;
        }

        if (count == seen)
        {
            return null;
        }

        seen = count;
        var moved = CursorMoved(from, to);
        var input = inputHns > from && inputHns < to;
        if (!moved && !input)
        {
            return null;
        }

        var ms = (to - from) / 10_000;
        if (now - lastNote < Quiet)
        {
            folded++;
            foldedLongest = Math.Max(foldedLongest, ms);
            return null;
        }

        var note = $"{ms} ms without a new frame though {(moved && input ? "the cursor moved and input came in" : moved ? "the cursor moved" : "input came in")}";
        if (folded > 0)
        {
            note += $"; {folded} more since the last note, longest {foldedLongest} ms";
        }

        lastNote = now;
        folded = 0;
        foldedLongest = 0;
        return note;
    }

    private bool CursorMoved(long from, long to)
    {
        long? first = null;
        foreach (var (at, point) in cursor)
        {
            if (at <= from || at >= to)
            {
                continue;
            }

            if (first is null)
            {
                first = point;
            }
            else if (point != first)
            {
                return true;
            }
        }

        return false;
    }

    public static string FrontApp()
    {
        try
        {
            var hwnd = Native.GetForegroundWindow();
            if (hwnd == IntPtr.Zero)
            {
                return "none";
            }

            Native.GetWindowThreadProcessId(hwnd, out var pid);
            using var p = Process.GetProcessById((int)pid);
            return p.ProcessName;
        }
        catch
        {
            return "?";
        }
    }
}
