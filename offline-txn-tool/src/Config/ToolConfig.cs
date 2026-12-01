using System.Text.Json;

namespace Pml3OfflineTool.Config;

/// <summary>Settings that belong only to this tool (config/tool_config.json). Every value has a default.</summary>
public sealed class ToolConfig
{
    public string AppConfigPath { get; set; } = "config/app_config.json";
    public string DefaultDbPath { get; set; } = "";

    public string? HostIpOverride { get; set; }
    public int? HostPortOverride { get; set; }
    public int? HostTxnTimeoutOverride { get; set; }

    public int BatchSize { get; set; } = 10;
    public int DelayBetweenTxnMs { get; set; }
    public int StopAfterConsecutiveHostErrors { get; set; } = 5;
    public bool BackupBeforeSend { get; set; }
    public string BackupDirectory { get; set; } = "backups";

    public string ExportDirectory { get; set; } = "exports";

    public string LogDirectory { get; set; } = "logs";
    public string LogMinimumLevel { get; set; } = "Information";
    public string LogRollingInterval { get; set; } = "Day";
    public int LogFileSizeLimitMb { get; set; } = 10;
    public int LogRetainedFileCount { get; set; } = 30;
    public bool LogIsoMessages { get; set; } = true;

    public string SourcePath { get; set; } = "(built-in defaults)";

    public static ToolConfig Load(string path)
    {
        var cfg = new ToolConfig();
        if (!File.Exists(path)) return cfg;

        var options = new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true };
        using var doc = JsonDocument.Parse(File.ReadAllText(path), options);
        var r = doc.RootElement;
        cfg.SourcePath = path;

        cfg.AppConfigPath = S(r, "appConfigPath") ?? cfg.AppConfigPath;
        cfg.DefaultDbPath = S(r, "defaultDbPath") ?? cfg.DefaultDbPath;

        if (r.TryGetProperty("host", out var h))
        {
            cfg.HostIpOverride = NullIfEmpty(S(h, "ipOverride"));
            cfg.HostPortOverride = I(h, "portOverride");
            cfg.HostTxnTimeoutOverride = I(h, "txnTimeoutSecondsOverride");
        }
        if (r.TryGetProperty("processing", out var p))
        {
            cfg.BatchSize = Math.Max(1, I(p, "batchSize") ?? cfg.BatchSize);
            cfg.DelayBetweenTxnMs = Math.Max(0, I(p, "delayBetweenTxnMs") ?? cfg.DelayBetweenTxnMs);
            cfg.StopAfterConsecutiveHostErrors = Math.Max(0, I(p, "stopAfterConsecutiveHostErrors") ?? cfg.StopAfterConsecutiveHostErrors);
            cfg.BackupBeforeSend = B(p, "backupBeforeSend") ?? cfg.BackupBeforeSend;
            cfg.BackupDirectory = S(p, "backupDirectory") ?? cfg.BackupDirectory;
        }
        if (r.TryGetProperty("export", out var e))
        {
            cfg.ExportDirectory = S(e, "directory") ?? cfg.ExportDirectory;
        }
        if (r.TryGetProperty("logging", out var l))
        {
            cfg.LogDirectory = S(l, "directory") ?? cfg.LogDirectory;
            cfg.LogMinimumLevel = S(l, "minimumLevel") ?? cfg.LogMinimumLevel;
            cfg.LogRollingInterval = S(l, "rollingInterval") ?? cfg.LogRollingInterval;
            cfg.LogFileSizeLimitMb = Math.Max(1, I(l, "fileSizeLimitMB") ?? cfg.LogFileSizeLimitMb);
            cfg.LogRetainedFileCount = Math.Max(1, I(l, "retainedFileCount") ?? cfg.LogRetainedFileCount);
            cfg.LogIsoMessages = B(l, "logIsoMessages") ?? cfg.LogIsoMessages;
        }
        return cfg;
    }

    private static string? NullIfEmpty(string? s) => string.IsNullOrWhiteSpace(s) ? null : s;

    private static string? S(JsonElement e, string key) =>
        e.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() : null;

    private static int? I(JsonElement e, string key) =>
        e.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.Number && v.TryGetInt32(out var i) ? i : null;

    private static bool? B(JsonElement e, string key) =>
        e.TryGetProperty(key, out var v) && (v.ValueKind == JsonValueKind.True || v.ValueKind == JsonValueKind.False)
            ? v.GetBoolean() : null;
}
