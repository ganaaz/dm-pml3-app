namespace Pml3OfflineTool.Data;

/// <summary>The Transactions columns used by the offline host flow (pml3app TransactionTable).</summary>
public sealed class TransactionRow
{
    public long RowId { get; set; }
    public string TransactionId { get; set; } = "";
    public string TrxType { get; set; } = "";
    public string ProcessingCode { get; set; } = "";
    public string Stan { get; set; } = "";
    public int Batch { get; set; }
    public string Amount { get; set; } = "";
    public string Time { get; set; } = "";
    public string Date { get; set; } = "";
    public string Year { get; set; } = "";
    public string MaskedPan { get; set; } = "";
    public string Ksn { get; set; } = "";
    public string PanEncrypted { get; set; } = "";
    public string IccData { get; set; } = "";
    public int IccDataLen { get; set; }
    public string AcqTransactionId { get; set; } = "";
    public string AcqUniqueTransactionId { get; set; } = "";
    public string TxnStatus { get; set; } = "";
    public string HostStatus { get; set; } = "";
    public int HostRetry { get; set; }
    public string HostError { get; set; } = "";
    public string HostErrorCategory { get; set; } = "";
    public string Rrn { get; set; } = "";
    public string AuthCode { get; set; } = "";
    public string HostResultCode { get; set; } = "";

    /// <summary>
    /// Raw host response bytes as lowercase hex (same as pml3app HostRawResponse). Null when nothing was received
    /// in this attempt, in which case the stored value is left as it is.
    /// </summary>
    public string? HostRawResponse { get; set; }

    /// <summary>Last four digits of the masked PAN, for logs (same idea as pml3app lastPanDigit).</summary>
    public string PanTail => MaskedPan.Length >= 4 ? MaskedPan[^4..] : MaskedPan;
}

public static class Status
{
    // appcodes.h
    public const string Success = "Success";
    public const string Failure = "Failure";
    public const string Pending = "Pending";
    public const string ErrorCategoryTimeout = "Timeout";
    public const string ErrorCategoryFailed = "Failed";
}
