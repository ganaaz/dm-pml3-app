using System.Globalization;
using Pml3OfflineTool.Config;
using Pml3OfflineTool.Data;
using Pml3OfflineTool.Util;

namespace Pml3OfflineTool.Iso;

public sealed class OfflineSaleResponse
{
    public string Amount { get; init; } = "";
    public string Stan { get; init; } = "";
    public string Time { get; init; } = "";
    public string Date { get; init; } = "";
    public string Rrn { get; init; } = "";
    public string AuthCode { get; init; } = "";
    public string ResponseCode { get; init; } = "";
}

/// <summary>
/// Builds the 0220 offline sale exactly like pml3app processHostOfflineTxn() + sale_offline.c, and maps the 0230 back.
/// </summary>
public static class OfflineSaleMessage
{
    // ISO8583_STATIC_DATA values set in initializeHostStaticData()
    public const string PosEntryMode = "72";
    public const string PosConditionCode = "02";

    public static (IsoResult Code, Dictionary<int, string> Values, string Error, string Narration) BuildFieldValues(TransactionRow t, AppConfig cfg)
    {
        // Values as pml3app sees them in TransactionTable (fixed size char buffers)
        string amount = Cut(t.Amount, 12);
        string stan = Cut(t.Stan, 6);
        string time = Cut(t.Time, 6);
        string date = Cut(t.Date, 4);
        string ksnDb = Cut(t.Ksn, 40);
        string pan = t.PanEncrypted;      // DE02_PAN_NUMBER[33]: anything longer than 32 fails copy_value
        string batch = t.Batch.ToString("D6", CultureInfo.InvariantCulture);

        // DE55: memcpy(iccData, iccDataLen)
        string icc = t.IccDataLen >= 0 && t.IccDataLen < t.IccData.Length ? t.IccData[..t.IccDataLen] : t.IccData;

        // DE53: "0020" + KSN
        string ksn = Cut("0020" + ksnDb, 44); // char ksn[45] via safe_strcat → max 44 chars

        // DE63: narration → upper hex, 124 chars
        string narration = GenerateNarration(cfg.StationId, Cut(t.AcqTransactionId, 12), Cut(t.AcqUniqueTransactionId, 20), amount);
        string narrationHex = Hex.AsciiToHexUpper(narration);
        if (narrationHex.Length > 124) narrationHex = narrationHex[..124];

        var values = new Dictionary<int, string>();
        var fixedValues = new (int Field, string Value)[]
        {
            (2, pan),
            (3, IsoDefinitions.SaleOffline.ReqProcCode),
            (4, amount),
            (11, stan),
            (12, time),
            (13, date),
            (22, PosEntryMode),
            (24, cfg.Nii),
            (25, PosConditionCode),
            (37, ""),          // memset 0 → packed as "000000000000"
            (38, "000000"),
            (41, cfg.TerminalId),
            (42, cfg.MerchantId),
            (53, ksn),
            (55, icc),
            (56, batch),
            (62, stan),        // invoice number = STAN
            (63, narrationHex),
        };

        // construct_transaction_request_object_for_offline_sale walks the request bitmap in order
        var byField = fixedValues.ToDictionary(x => x.Field, x => x.Value);
        foreach (var field in IsoDefinitions.FieldsInBitmap(IsoDefinitions.SaleOffline.Req1To32, IsoDefinitions.SaleOffline.Req33To64))
        {
            if (!byField.TryGetValue(field, out var v)) continue; // "No Case for Field"
            var r = IsoPackager.CopyValue(values, field, v, out var err);
            if (r != IsoResult.TXN_SUCCESS) return (r, values, err, narration);
        }
        return (IsoResult.TXN_SUCCESS, values, "", narration);
    }

    /// <summary>
    /// commonutil.c generateNarrationData(): "EXT " + stationId + " GLB DR " + amount[8..12], space padded to 30,
    /// then acqTransactionId + acqUniqueTransactionId. Buffer is char[63] → max 62 chars.
    /// </summary>
    public static string GenerateNarration(string stationId, string acqTrxId, string acqUniqueTrxId, string amount)
    {
        string onlyAmount = amount.Length > 8 ? amount.Substring(8, Math.Min(4, amount.Length - 8)) : "";
        string n = "EXT " + stationId + " GLB DR " + onlyAmount;
        if (n.Length < 30) n = n.PadRight(30, ' ');
        n += acqTrxId + acqUniqueTrxId;
        return n.Length > 62 ? n[..62] : n;
    }

    /// <summary>construct_transaction_response_object_for_offline_sale()</summary>
    public static OfflineSaleResponse MapResponse(ParseResult p) => new()
    {
        Amount = p.Values.GetValueOrDefault(4, ""),
        Stan = p.Values.GetValueOrDefault(11, ""),
        Time = p.Values.GetValueOrDefault(12, ""),
        Date = p.Values.GetValueOrDefault(13, ""),
        Rrn = Hex.HexToAscii(p.Values.GetValueOrDefault(37, "")),
        AuthCode = Hex.HexToAscii(p.Values.GetValueOrDefault(38, "")),
        ResponseCode = Hex.HexToAscii(p.Values.GetValueOrDefault(39, "")),
    };

    private static string Cut(string? s, int max) => s == null ? "" : s.Length > max ? s[..max] : s;
}
