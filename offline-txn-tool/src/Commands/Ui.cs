namespace Pml3OfflineTool.Commands;

/// <summary>Small console helpers.</summary>
public static class Ui
{
    public static string Ask(string prompt, string? defaultValue = null)
    {
        Console.Write(defaultValue is { Length: > 0 } ? $"{prompt} [{defaultValue}]: " : $"{prompt}: ");
        var line = Console.ReadLine();
        if (line == null) return defaultValue ?? "";       // stdin closed
        line = line.Trim();
        return line.Length == 0 ? defaultValue ?? "" : line;
    }

    /// <summary>Paths dragged into a Windows console arrive quoted.</summary>
    public static string CleanPath(string p) => p.Trim().Trim('"', '\'').Trim();

    public static bool Confirm(string prompt)
    {
        var a = Ask(prompt + " (y/N)");
        return a.Equals("y", StringComparison.OrdinalIgnoreCase) || a.Equals("yes", StringComparison.OrdinalIgnoreCase);
    }

    public static void Header(string title)
    {
        Console.WriteLine();
        Console.WriteLine(title);
        Console.WriteLine(new string('-', Math.Clamp(title.Length, 40, 100)));
    }

    public static void Color(ConsoleColor c, string text)
    {
        var old = Console.ForegroundColor;
        Console.ForegroundColor = c;
        Console.WriteLine(text);
        Console.ForegroundColor = old;
    }

    public static void Error(string text) => Color(ConsoleColor.Red, text);
    public static void Warn(string text) => Color(ConsoleColor.Yellow, text);
    public static void Ok(string text) => Color(ConsoleColor.Green, text);

    public static void Table(IReadOnlyList<string> headers, IEnumerable<IReadOnlyList<string>> rows, ISet<int>? rightAlign = null)
    {
        var all = rows.ToList();
        var widths = headers.Select((h, i) => Math.Max(h.Length, all.Count == 0 ? 0 : all.Max(r => r[i].Length))).ToArray();
        string Fmt(IReadOnlyList<string> r) => string.Join("  ", r.Select((c, i) =>
            rightAlign != null && rightAlign.Contains(i) ? c.PadLeft(widths[i]) : c.PadRight(widths[i])));
        Console.WriteLine("  " + Fmt(headers));
        Console.WriteLine("  " + string.Join("  ", widths.Select(w => new string('-', w))));
        foreach (var r in all) Console.WriteLine("  " + Fmt(r));
    }
}
