using System.Globalization;
using System.Text.Json;
using Pml3OfflineTool.Config;
using Pml3OfflineTool.Data;
using Pml3OfflineTool.Host;
using Pml3OfflineTool.Processing;
using Pml3OfflineTool.Util;
using Serilog;

namespace Pml3OfflineTool.Commands;

/// <summary>The tool's operations, shared by the interactive menu and the command line.</summary>
public sealed class ToolCommands
{
    private readonly ToolConfig _tool;
    private readonly AppConfig? _app;
    private readonly TransactionRepository _repo;
    private bool _backupDone;

    public ToolCommands(ToolConfig tool, AppConfig? app, TransactionRepository repo)
    {
        _tool = tool;
        _app = app;
        _repo = repo;
    }

    private static string Money(double v) => v.ToString("N2", CultureInfo.InvariantCulture);
    private static string N(long v) => v.ToString("N0", CultureInfo.InvariantCulture);

    // ------------------------------------------------------------------ summary

    public void Summary()
    {
        var s = _repo.GetSummary();
        Log.Information("Summary requested. Total {Total}, eligible pending {Pending}, host success {Success}, host failure {Failure}",
            s.TotalRows, s.EligiblePending, s.HostSuccess, s.HostFailure);

        Ui.Header($"Summary  -  {_repo.Path}");
        Ui.Table(new[] { "Item", "Count" }, new[]
        {
            new[] { "Total transactions", N(s.TotalRows) },
            new[] { "Host Success (sent and approved)", N(s.HostSuccess) },
            new[] { "Host Pending - offline sale, to be sent", N(s.EligiblePending) },
            new[] { "  amount of the above (Rs)", Money(s.EligiblePendingAmount) },
            new[] { "Host Pending - all types", N(s.HostPendingAll) },
            new[] { "Host Failure", N(s.HostFailure) },
            new[] { "Transaction status Failure", N(s.TxnFailure) },
            new[] { "Reversal Pending", N(s.ReversalPending) },
        }, new HashSet<int> { 1 });
    }

    // ------------------------------------------------------------------ export

    public string Export(string filter, long limit, string? outPath, bool toStdout)
    {
        if (!filter.StartsWith("id:", StringComparison.OrdinalIgnoreCase)) TransactionRepository.FilterWhere(filter); // validate early

        Stream stream;
        string target;
        if (toStdout)
        {
            stream = Console.OpenStandardOutput();
            target = "(stdout)";
        }
        else
        {
            var safeFilter = string.Concat(filter.Select(c => char.IsLetterOrDigit(c) || c == '-' ? c : '_'));
            target = outPath is { Length: > 0 }
                ? Path.GetFullPath(outPath)
                : Path.Combine(AppInfo.Resolve(_tool.ExportDirectory), $"transactions_{safeFilter}_{DateTime.Now:yyyyMMdd_HHmmss}.json");
            Directory.CreateDirectory(Path.GetDirectoryName(target)!);
            stream = File.Create(target);
        }

        long count;
        using (stream)
        using (var w = new Utf8JsonWriter(stream, new JsonWriterOptions { Indented = true }))
        {
            w.WriteStartObject();
            w.WriteString("tool", AppInfo.Name);
            w.WriteString("version", AppInfo.Version);
            w.WriteString("exportedAt", DateTime.Now.ToString("yyyy-MM-ddTHH:mm:ss", CultureInfo.InvariantCulture));
            w.WriteString("db", _repo.Path);
            w.WriteString("filter", filter);
            w.WritePropertyName("transactions");
            count = _repo.ExportJson(w, filter, limit);
            w.WriteNumber("count", count);
            w.WriteEndObject();
        }

        Log.Information("Exported {Count} transactions (filter {Filter}, limit {Limit}) to {Target}", count, filter, limit, target);
        if (!toStdout) Ui.Ok($"Exported {N(count)} transaction(s) to {target}");
        return target;
    }

    // ------------------------------------------------------------------ send

    public async Task<RunSummary?> SendAsync(int count, bool assumeYes, CancellationToken ct)
    {
        if (!RequireAppConfig()) return null;
        if (!_app!.UseIsoHost)
        {
            Ui.Error("useISOHost is false in app_config.json. pml3app does not send offline transactions in that mode (\"Not supported\").");
            return null;
        }

        var host = MakeHostClient();
        long pending = _repo.CountEligiblePending();
        if (pending == 0) { Ui.Warn("There are no offline transactions available to send to host."); return null; }

        int target = count <= 0 ? (int)Math.Min(pending, int.MaxValue) : (int)Math.Min(count, pending);
        Console.WriteLine($"  Pending offline sale : {N(pending)}. Will send : {N(target)} (oldest first) to host {host.Endpoint}, timeout {HostTimeout}s.");

        if (!assumeYes && !Ui.Confirm($"  Send {target} transaction(s) to {host.Endpoint} now?"))
        {
            Console.WriteLine("  Cancelled.");
            return null;
        }

        if (_tool.BackupBeforeSend && !_backupDone)
        {
            var dest = Path.Combine(AppInfo.Resolve(_tool.BackupDirectory),
                $"{Path.GetFileNameWithoutExtension(_repo.Path)}_{DateTime.Now:yyyyMMdd_HHmmss}.db");
            _repo.Backup(dest);
            _backupDone = true;
            Console.WriteLine($"  DB backup taken : {dest}");
            Log.Information("DB backup taken before sending : {Dest}", dest);
        }

        Console.WriteLine("  Press Ctrl+C to stop after the current transaction.");
        Console.WriteLine();

        var processor = new OfflineProcessor(_repo, _app, _tool, host)
        {
            OnTxnStart = (pos, total, id) => Console.WriteLine($"  [{pos}/{total}] {id}"),
            Step = m => Ui.Color(ConsoleColor.Gray, $"      {DateTime.Now:HH:mm:ss.fff}  {m}"),
        };
        var summary = await processor.RunAsync(target, (done, total, o) =>
        {
            var (color, label) = o.Kind switch
            {
                OutcomeKind.Approved => (ConsoleColor.Green, "APPROVED"),
                OutcomeKind.Declined => (ConsoleColor.Yellow, $"DECLINED RC {(o.ResponseCode == "" ? "--" : o.ResponseCode)}"),
                OutcomeKind.HostError => (ConsoleColor.Red, "ERROR"),
                _ => (ConsoleColor.DarkGray, "SKIPPED"),
            };
            var extra = o.Kind switch
            {
                OutcomeKind.Approved => $"RRN {o.Rrn}",
                OutcomeKind.Declined => $"RRN {o.Rrn}",
                _ => o.Detail,
            };
            Ui.Color(color, $"      => {label}  {extra}  ({o.ElapsedMs} ms)");
            Console.WriteLine();
        }, ct);

        Ui.Header("Run result");
        Ui.Table(new[] { "Item", "Count" }, new[]
        {
            new[] { "Requested", N(summary.Requested) },
            new[] { "Sent", N(summary.Attempted) },
            new[] { "Approved (now Host Success)", N(summary.Approved) },
            new[] { "Declined (left Pending)", N(summary.Declined) },
            new[] { "Host / comms errors (left Pending, retry +1)", N(summary.HostErrors) },
            new[] { "Skipped (no longer pending)", N(summary.Skipped) },
        }, new HashSet<int> { 1 });
        foreach (var kv in summary.DeclinesByCode) Console.WriteLine($"    declined with RC {kv.Key} : {kv.Value}");
        foreach (var kv in summary.ErrorsByType) Console.WriteLine($"    {kv.Key} : {kv.Value}");
        Console.WriteLine($"  Time taken : {summary.Elapsed:hh\\:mm\\:ss}");
        if (summary.StopReason != "") Ui.Warn($"  {summary.StopReason}");
        Console.WriteLine($"  Remaining pending offline sale : {N(_repo.CountEligiblePending())}");
        return summary;
    }

    // ------------------------------------------------------------------ helpers

    private string HostIp => _tool.HostIpOverride ?? _app!.HostIp;
    private int HostPort => _tool.HostPortOverride ?? _app!.HostPort;
    private int HostTimeout => _tool.HostTxnTimeoutOverride ?? _app!.HostTxnTimeout;

    private HostClient MakeHostClient() => new(HostIp, HostPort, HostTimeout);

    private bool RequireAppConfig()
    {
        if (_app == null)
        {
            Ui.Error($"app_config.json is not loaded. Copy pml3app config/app_config.json to {AppInfo.Resolve(_tool.AppConfigPath)} or pass --app-config <path>.");
            return false;
        }
        var errors = _app.Validate();
        if (_tool.HostIpOverride != null || _tool.HostPortOverride != null || _tool.HostTxnTimeoutOverride != null)
            errors.RemoveAll(e => e.StartsWith("host", StringComparison.Ordinal));
        if (errors.Count > 0)
        {
            foreach (var e in errors) Ui.Error("  app_config: " + e);
            return false;
        }
        return true;
    }
}
