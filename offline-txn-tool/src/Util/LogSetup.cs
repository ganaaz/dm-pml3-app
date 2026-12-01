using Pml3OfflineTool.Config;
using Serilog;
using Serilog.Events;

namespace Pml3OfflineTool.Util;

public static class LogSetup
{
    public static string LogFilePattern { get; private set; } = "";

    /// <summary>Rotating file log: new file per interval and when the size limit is reached; old files are deleted beyond the retained count.</summary>
    public static void Init(ToolConfig cfg)
    {
        var dir = AppInfo.Resolve(cfg.LogDirectory);
        Directory.CreateDirectory(dir);
        LogFilePattern = Path.Combine(dir, "pml3-offline-tool-.log");

        var level = Enum.TryParse<LogEventLevel>(cfg.LogMinimumLevel, true, out var l) ? l : LogEventLevel.Information;
        var interval = Enum.TryParse<RollingInterval>(cfg.LogRollingInterval, true, out var ri) ? ri : RollingInterval.Day;

        Log.Logger = new LoggerConfiguration()
            .MinimumLevel.Is(level)
            .Enrich.WithProperty("App", "Offline-Tool")
            .WriteTo.File(
                LogFilePattern,
                rollingInterval: interval,
                fileSizeLimitBytes: (long)cfg.LogFileSizeLimitMb * 1024 * 1024,
                rollOnFileSizeLimit: true,
                retainedFileCountLimit: cfg.LogRetainedFileCount,
                shared: false,
                flushToDiskInterval: TimeSpan.FromSeconds(1),
                outputTemplate: "{Timestamp:yyyy-MM-dd HH:mm:ss.fff} [{Level:u3}] [{TxnId}] [{Pan}] {Message:lj}{NewLine}{Exception}")
            .CreateLogger();
    }
}
