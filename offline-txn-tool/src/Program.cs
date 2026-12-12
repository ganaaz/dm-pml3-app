using System.Globalization;
using Pml3OfflineTool.Commands;
using Pml3OfflineTool.Config;
using Pml3OfflineTool.Data;
using Pml3OfflineTool.Host;
using Pml3OfflineTool.Util;
using Serilog;

namespace Pml3OfflineTool;

public static class Program
{
    private static CancellationTokenSource? _runCts;

    public static async Task<int> Main(string[] args)
    {
        CultureInfo.DefaultThreadCurrentCulture = CultureInfo.InvariantCulture;
        var opts = Args.Parse(args);

        Console.WriteLine(new string('=', AppInfo.Banner.Length));
        Console.WriteLine(AppInfo.Banner);
        Console.WriteLine(new string('=', AppInfo.Banner.Length));

        if (opts.Command is "help" or "--help" or "-h" or "/?") { PrintHelp(); return 0; }
        if (opts.Command is "version" or "--version") return 0;

        ToolConfig tool;
        try
        {
            tool = ToolConfig.Load(opts.Get("tool-config") is { } tc ? Path.GetFullPath(tc) : AppInfo.Resolve("config/tool_config.json"));
        }
        catch (Exception ex)
        {
            Ui.Error($"Cannot read tool_config.json: {ex.Message}");
            return 2;
        }

        LogSetup.Init(tool);
        Log.Information("==== {Banner} started. Args: {Args}", AppInfo.Banner, string.Join(' ', args));

        Console.CancelKeyPress += (_, e) =>
        {
            if (_runCts is { IsCancellationRequested: false })
            {
                e.Cancel = true; // first Ctrl+C: finish the current transaction, then stop
                _runCts.Cancel();
                Ui.Warn("  Stop requested - finishing the current transaction... (press Ctrl+C again to force quit)");
                Log.Warning("Stop requested by user (Ctrl+C)");
            }
        };

        try
        {
            if (opts.Command == "mock-host")
            {
                _runCts = new CancellationTokenSource();
                await MockHost.RunAsync(opts.GetInt("port") ?? 5804, opts.Get("rc") ?? "00", opts.GetInt("delay-ms") ?? 0, opts.Has("no-reply"), _runCts.Token);
                return 0;
            }

            bool interactive = opts.Command == null;
            // The tool runs on its own machine: app_config.json must be present locally (next to the exe by default).
            var app = LoadAppConfig(tool, opts, interactive);
            if (app == null)
            {
                Ui.Error($"app_config.json is required. Copy pml3app config/app_config.json to {AppInfo.Resolve(tool.AppConfigPath)} or pass --app-config <path>.");
                return 2;
            }

            // The DB (copied from the device) is always asked at start in interactive mode; --db is required on the command line.
            var suggestedDb = opts.Get("db") ?? (tool.DefaultDbPath.Length > 0 ? tool.DefaultDbPath : null);
            var repo = interactive ? OpenDb(null, true, suggestedDb) : OpenDb(suggestedDb, false, null);
            if (repo == null) return 2;

            try
            {
                var cmds = new ToolCommands(tool, app, repo);
                if (interactive) return await InteractiveAsync(tool, app, repo, cmds);
                return await RunCommandAsync(opts, cmds);
            }
            finally
            {
                repo.Dispose();
            }
        }
        catch (Exception ex)
        {
            Ui.Error("Error: " + ex.Message);
            Log.Error(ex, "Unhandled error");
            return 1;
        }
        finally
        {
            Log.Information("==== Tool exit");
            await Log.CloseAndFlushAsync();
        }
    }

    private static async Task<int> RunCommandAsync(Args opts, ToolCommands cmds)
    {
        switch (opts.Command)
        {
            case "summary":
                cmds.Summary();
                return 0;
            case "export":
                cmds.Export(opts.Get("filter") ?? (opts.Get("id") is { } id ? "id:" + id : "pending"),
                    opts.GetInt("limit") ?? 0, opts.Get("out"), opts.Has("stdout"));
                return 0;
            case "send":
                var countText = opts.Get("count");
                if (countText == null) { Ui.Error("send needs --count <n|all>"); return 2; }
                int count = countText.Equals("all", StringComparison.OrdinalIgnoreCase) ? 0 : int.Parse(countText, CultureInfo.InvariantCulture);
                if (count < 0) { Ui.Error("--count must be > 0 or 'all'"); return 2; }
                _runCts = new CancellationTokenSource();
                var s = await cmds.SendAsync(count, opts.Has("yes"), _runCts.Token);
                return s == null ? 1 : s.HostErrors > 0 ? 3 : 0;
            default:
                Ui.Error($"Unknown command '{opts.Command}'.");
                PrintHelp();
                return 2;
        }
    }

    private static async Task<int> InteractiveAsync(ToolConfig tool, AppConfig? app, TransactionRepository repo, ToolCommands cmds)
    {
        cmds.Summary();
        while (true)
        {
            Ui.Header($"Menu  -  DB: {repo.Path}");
            Console.WriteLine("  1) Summary - success / pending / failed counts");
            Console.WriteLine("  2) Export transactions as JSON");
            Console.WriteLine("  3) Send pending offline transactions to host");
            Console.WriteLine("  4) Open another DB");
            Console.WriteLine("  0) Exit");
            var choice = Ui.Ask("Choose");
            try
            {
                switch (choice)
                {
                    case "1":
                        cmds.Summary();
                        break;
                    case "2":
                        Console.WriteLine($"  Filters: {string.Join(", ", TransactionRepository.ExportFilters)}, or id:<TransactionId>");
                        var filter = Ui.Ask("  Filter", "pending");
                        var limitText = Ui.Ask("  Max rows (0 = all)", "0");
                        var outPath = Ui.CleanPath(Ui.Ask("  Output file (blank = exports folder)", ""));
                        cmds.Export(filter, long.TryParse(limitText, out var lim) ? lim : 0, outPath.Length > 0 ? outPath : null, false);
                        break;
                    case "3":
                        var c = Ui.Ask("  How many transactions to send? (number or 'all', blank = cancel)", "");
                        if (c.Length == 0) break;
                        int n;
                        if (c.Equals("all", StringComparison.OrdinalIgnoreCase)) n = 0;
                        else if (!int.TryParse(c, out n) || n <= 0) { Ui.Error("  Enter a positive number or 'all'."); break; }
                        _runCts = new CancellationTokenSource();
                        await cmds.SendAsync(n, false, _runCts.Token);
                        _runCts = null;
                        break;
                    case "4":
                        var newRepo = OpenDb(null, true, null);
                        if (newRepo != null)
                        {
                            repo.Dispose();
                            repo = newRepo;
                            cmds = new ToolCommands(tool, app, repo);
                            cmds.Summary();
                        }
                        break;
                    case "0":
                    case "q":
                    case "exit":
                        repo.Dispose();
                        return 0;
                    case "":
                        if (Console.IsInputRedirected) { repo.Dispose(); return 0; } // end of piped input
                        break;
                    default:
                        Ui.Warn("  Unknown option.");
                        break;
                }
            }
            catch (Exception ex)
            {
                _runCts = null;
                Ui.Error("  Error: " + ex.Message);
                Log.Error(ex, "Menu action {Choice} failed", choice);
            }
        }
    }

    private static AppConfig? LoadAppConfig(ToolConfig tool, Args opts, bool interactive)
    {
        var path = opts.Get("app-config") is { } p ? Path.GetFullPath(p) : AppInfo.Resolve(tool.AppConfigPath);
        while (true)
        {
            if (File.Exists(path))
            {
                try
                {
                    var app = AppConfig.Load(path);
                    Log.Information("App config loaded from {Path}: TID {Tid}, MID {Mid}, host {Ip}:{Port}, timeout {Timeout}s, NII {Nii}, TPDU {Tpdu}, station {Station}, useISOHost {Iso}",
                        path, app.TerminalId, app.MerchantId, app.HostIp, app.HostPort, app.HostTxnTimeout, app.Nii, app.Tpdu, app.StationId, app.UseIsoHost);
                    foreach (var e in app.Validate()) { Ui.Warn("app_config: " + e); Log.Warning("app_config: {Problem}", e); }
                    Console.WriteLine($"App config : {path}");
                    return app;
                }
                catch (Exception ex)
                {
                    Ui.Error($"Cannot read {path}: {ex.Message}");
                    Log.Error(ex, "Cannot read app config {Path}", path);
                }
            }
            else
            {
                Ui.Warn($"app_config.json not found at {path}");
            }

            if (!interactive || Console.IsInputRedirected) return null;
            var answer = Ui.CleanPath(Ui.Ask("Path to the local copy of app_config.json (blank = exit)", ""));
            if (answer.Length == 0) return null;
            path = Path.GetFullPath(answer);
        }
    }

    private static TransactionRepository? OpenDb(string? path, bool interactive, string? suggested)
    {
        while (true)
        {
            if (string.IsNullOrWhiteSpace(path))
            {
                if (!interactive) { Ui.Error("No DB given. Use --db <path to trxdata-pml3.db>."); return null; }
                path = Ui.CleanPath(Ui.Ask("Path of the DB copied from the device (trxdata-pml3.db), blank = exit", suggested));
                if (path.Length == 0) return null;
            }
            var full = Path.GetFullPath(Ui.CleanPath(path));
            try
            {
                var repo = TransactionRepository.Open(full);
                Log.Information("DB opened : {Path}", full);
                if (repo.MissingOptional.Count > 0)
                    Ui.Warn($"DB is missing optional columns ({string.Join(", ", repo.MissingOptional)}); empty values are used for them.");
                if (!repo.HasHostRawResponse)
                    Ui.Warn("DB has no HostRawResponse column (older pml3app); raw host responses will not be stored.");
                return repo;
            }
            catch (Exception ex)
            {
                Ui.Error($"Cannot open DB {full}: {ex.Message}");
                Log.Error("Cannot open DB {Path}: {Error}", full, ex.Message);
                if (!interactive) return null;
                path = null;
            }
        }
    }

    private static void PrintHelp()
    {
        Console.WriteLine("""

        Usage:
          Pml3OfflineTool                                   interactive menu (asks for the DB path)
          Pml3OfflineTool summary  --db <file>              success / pending / failed counts
          Pml3OfflineTool export   --db <file> [--filter pending|host-success|host-failure|host-pending-all|txn-failure|reversal-pending|all]
                                   [--id <TransactionId>] [--limit <n>] [--out <file.json> | --stdout]
          Pml3OfflineTool send     --db <file> --count <n|all> [--yes]    send pending offline sales to host
          Pml3OfflineTool mock-host [--port 5804] [--rc 00] [--delay-ms 0] [--no-reply]   test host

        Common options:
          --app-config <file>   pml3app app_config.json copy (default: config/app_config.json next to the exe)
          --tool-config <file>  tool settings (default: config/tool_config.json next to the exe)

        Exit codes: 0 ok, 1 error, 2 bad input / config, 3 send finished with host errors
        """);
    }

    /// <summary>Minimal "command --key value --flag" parser.</summary>
    private sealed class Args
    {
        private readonly Dictionary<string, string?> _opts = new(StringComparer.OrdinalIgnoreCase);
        public string? Command { get; private set; }

        public static Args Parse(string[] args)
        {
            var a = new Args();
            for (int i = 0; i < args.Length; i++)
            {
                var s = args[i];
                if (s.StartsWith("--", StringComparison.Ordinal) && s.Length > 2)
                {
                    var key = s[2..];
                    string? val = null;
                    int eq = key.IndexOf('=');
                    if (eq > 0) { val = key[(eq + 1)..]; key = key[..eq]; }
                    else if (i + 1 < args.Length && !args[i + 1].StartsWith("--", StringComparison.Ordinal)) val = args[++i];
                    a._opts[key] = val;
                }
                else if (a.Command == null) a.Command = s.ToLowerInvariant();
            }
            return a;
        }

        public string? Get(string k) => _opts.TryGetValue(k, out var v) ? v : null;
        public bool Has(string k) => _opts.ContainsKey(k);
        public int? GetInt(string k) => int.TryParse(Get(k), NumberStyles.Integer, CultureInfo.InvariantCulture, out var v) ? v : null;
    }
}
