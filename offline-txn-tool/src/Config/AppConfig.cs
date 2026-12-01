using System.Text.Json;

namespace Pml3OfflineTool.Config;

/// <summary>
/// The subset of pml3app's config/app_config.json used by the offline host flow.
/// Values are truncated to the same buffer sizes pml3app uses (struct applicationConfig),
/// so the packed ISO message is identical.
/// </summary>
public sealed class AppConfig
{
    public string TerminalId { get; init; } = "";   // char[9]
    public string MerchantId { get; init; } = "";   // char[16]
    public string Nii { get; init; } = "";          // char[4]
    public string Tpdu { get; init; } = "";         // char[11]
    public string HostIp { get; init; } = "";       // char[16]
    public int HostPort { get; init; }
    public int HostTxnTimeout { get; init; }
    public int HostMaxRetry { get; init; }
    public int HostProcessTimeInMinutes { get; init; }
    public string StationId { get; init; } = "";    // char[20]
    public bool UseIsoHost { get; init; } = true;
    public string SourcePath { get; init; } = "";

    public static AppConfig Load(string path)
    {
        var options = new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true };
        using var doc = JsonDocument.Parse(File.ReadAllText(path), options);
        var root = doc.RootElement;

        return new AppConfig
        {
            SourcePath = path,
            TerminalId = Trunc(Str(root, "terminalId"), 8),
            MerchantId = Trunc(Str(root, "merchantId"), 15),
            Nii = Trunc(Str(root, "nii"), 3),
            Tpdu = Trunc(Str(root, "tpdu"), 10),
            HostIp = Trunc(Str(root, "hostIP"), 15),
            HostPort = Int(root, "hostPort"),
            HostTxnTimeout = Int(root, "hostTxnTimeout"),
            HostMaxRetry = Int(root, "hostMaxRetry"),
            HostProcessTimeInMinutes = Int(root, "hostProcessTimeInMinutes"),
            StationId = Trunc(Str(root, "stationId"), 19),
            // pml3app: useISOHost defaults to true when the key is missing
            UseIsoHost = !root.TryGetProperty("useISOHost", out var u) || u.ValueKind != JsonValueKind.False,
        };
    }

    /// <summary>Returns the list of problems that would make the host message invalid.</summary>
    public List<string> Validate()
    {
        var errors = new List<string>();
        if (Tpdu.Length != 10 || !Tpdu.All(Uri.IsHexDigit)) errors.Add($"tpdu must be 10 hex characters (found '{Tpdu}')");
        if (string.IsNullOrWhiteSpace(TerminalId)) errors.Add("terminalId is empty");
        if (string.IsNullOrWhiteSpace(MerchantId)) errors.Add("merchantId is empty");
        if (string.IsNullOrWhiteSpace(Nii) || !Nii.All(char.IsDigit)) errors.Add($"nii must be numeric (found '{Nii}')");
        if (string.IsNullOrWhiteSpace(HostIp)) errors.Add("hostIP is empty");
        if (HostPort <= 0 || HostPort > 65535) errors.Add($"hostPort is invalid ({HostPort})");
        if (HostTxnTimeout <= 0) errors.Add($"hostTxnTimeout must be > 0 ({HostTxnTimeout})");
        return errors;
    }

    private static string Str(JsonElement root, string key) =>
        root.TryGetProperty(key, out var v) && v.ValueKind != JsonValueKind.Null
            ? (v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : v.GetRawText())
            : "";

    private static int Int(JsonElement root, string key)
    {
        if (!root.TryGetProperty(key, out var v)) return 0;
        if (v.ValueKind == JsonValueKind.Number && v.TryGetInt32(out var i)) return i;
        if (v.ValueKind == JsonValueKind.String && int.TryParse(v.GetString(), out i)) return i;
        return 0;
    }

    private static string Trunc(string s, int max) => s.Length > max ? s[..max] : s;
}
