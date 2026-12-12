using Pml3OfflineTool.Config;
using Pml3OfflineTool.Data;
using Pml3OfflineTool.Host;
using Pml3OfflineTool.Iso;
using Serilog;

namespace Pml3OfflineTool.Processing;

public enum OutcomeKind { Approved, Declined, HostError, Skipped }

public sealed record TxnOutcome(string TransactionId, OutcomeKind Kind, IsoResult Code, string ResponseCode, string Rrn, string Detail, long ElapsedMs);

public sealed class RunSummary
{
    public int Requested { get; set; }
    public int Attempted { get; set; }
    public int Approved { get; set; }
    public int Declined { get; set; }
    public int HostErrors { get; set; }
    public int Skipped { get; set; }
    public bool StoppedByUser { get; set; }
    public string StopReason { get; set; } = "";
    public Dictionary<string, int> ErrorsByType { get; } = new();
    public Dictionary<string, int> DeclinesByCode { get; } = new();
    public TimeSpan Elapsed { get; set; }
}

public sealed class OfflineProcessor
{
    private readonly TransactionRepository _repo;
    private readonly AppConfig _app;
    private readonly ToolConfig _tool;
    private readonly HostClient _host;
    private readonly ILogger _log;

    /// <summary>Called with each processing step of a transaction (connecting, sent, received, DB updated ...).</summary>
    public Action<string>? Step { get; set; }

    /// <summary>Called before each transaction: (position, total, transactionId).</summary>
    public Action<int, int, string>? OnTxnStart { get; set; }

    public OfflineProcessor(TransactionRepository repo, AppConfig app, ToolConfig tool, HostClient host)
    {
        _repo = repo;
        _app = app;
        _tool = tool;
        _host = host;
        _log = Log.ForContext("Ctx", "OfflineTxn");
    }

    /// <summary>Builds the 0220 for a row (ISO fields + packed message).</summary>
    public static (PackResult Pack, string Narration, string Error) BuildRequest(TransactionRow t, AppConfig app)
    {
        var (code, values, err, narration) = OfflineSaleMessage.BuildFieldValues(t, app);
        if (code != IsoResult.TXN_SUCCESS)
            return (new PackResult { Code = code, Error = err }, narration, err);
        var pack = IsoPackager.Pack(IsoDefinitions.SaleOffline, app.Tpdu, values);
        return (pack, narration, pack.Error);
    }

    /// <summary>
    /// Sends up to <paramref name="maxCount"/> eligible pending transactions (oldest first, by RowId), one at a time,
    /// writing each result to the DB as soon as it is received. maxCount &lt;= 0 means all.
    /// </summary>
    public async Task<RunSummary> RunAsync(int maxCount, Action<int, int, TxnOutcome> onResult, CancellationToken ct)
    {
        var sw = System.Diagnostics.Stopwatch.StartNew();
        long total = _repo.CountEligiblePending();
        int target = maxCount <= 0 ? (int)Math.Min(total, int.MaxValue) : (int)Math.Min(maxCount, total);
        var summary = new RunSummary { Requested = target };

        _log.Information("Host offline sale run started. Eligible pending : {Total}, requested : {Target}, host : {Host}, batch size : {Batch}",
            total, target, _host.Endpoint, _tool.BatchSize);

        long lastRowId = 0;
        int consecutiveHostErrors = 0;

        while (summary.Attempted + summary.Skipped < target)
        {
            if (ct.IsCancellationRequested) { summary.StoppedByUser = true; summary.StopReason = "Stopped by user"; break; }

            int pageSize = Math.Min(_tool.BatchSize, target - summary.Attempted - summary.Skipped);
            var page = _repo.GetEligiblePendingPage(lastRowId, pageSize);
            if (page.Count == 0) { _log.Information("No more eligible pending transactions"); break; }
            _log.Debug("Total records to be sent in this batch : {Count}", page.Count);

            foreach (var (txnId, rowId) in page)
            {
                lastRowId = rowId;
                if (ct.IsCancellationRequested) { summary.StoppedByUser = true; summary.StopReason = "Stopped by user"; break; }

                // Not cancellable: once a transaction is sent we always wait for its result and save it,
                // Ctrl+C stops the run only between transactions.
                OnTxnStart?.Invoke(summary.Attempted + summary.Skipped + 1, target, txnId);
                var outcome = await ProcessOneAsync(txnId, CancellationToken.None);
                switch (outcome.Kind)
                {
                    case OutcomeKind.Approved: summary.Attempted++; summary.Approved++; consecutiveHostErrors = 0; break;
                    case OutcomeKind.Declined:
                        summary.Attempted++; summary.Declined++; consecutiveHostErrors = 0;
                        Inc(summary.DeclinesByCode, outcome.ResponseCode == "" ? "(none)" : outcome.ResponseCode);
                        break;
                    case OutcomeKind.HostError:
                        summary.Attempted++; summary.HostErrors++;
                        Inc(summary.ErrorsByType, IsoDefinitions.ErrorString(outcome.Code));
                        if (IsConnectivityError(outcome.Code)) consecutiveHostErrors++; else consecutiveHostErrors = 0;
                        break;
                    default: summary.Skipped++; break;
                }
                onResult(summary.Attempted + summary.Skipped, target, outcome);

                if (_tool.StopAfterConsecutiveHostErrors > 0 && consecutiveHostErrors >= _tool.StopAfterConsecutiveHostErrors)
                {
                    summary.StopReason = $"Stopped after {consecutiveHostErrors} consecutive host connection errors / timeouts";
                    _log.Warning(summary.StopReason);
                    break;
                }

                if (_tool.DelayBetweenTxnMs > 0 && summary.Attempted + summary.Skipped < target)
                {
                    try { await Task.Delay(_tool.DelayBetweenTxnMs, ct); } catch (OperationCanceledException) { }
                }
            }
            if (summary.StopReason != "") break;
        }

        summary.Elapsed = sw.Elapsed;
        _log.Information("Host offline sale run finished. Attempted : {Attempted}, approved : {Approved}, declined : {Declined}, host errors : {Errors}, skipped : {Skipped}, time : {Elapsed}. {Reason}",
            summary.Attempted, summary.Approved, summary.Declined, summary.HostErrors, summary.Skipped, summary.Elapsed, summary.StopReason);
        return summary;
    }

    /// <summary>processHostOfflineTxn() + updateHostResponse() for one transaction.</summary>
    public async Task<TxnOutcome> ProcessOneAsync(string transactionId, CancellationToken ct)
    {
        var sw = System.Diagnostics.Stopwatch.StartNew();
        var trx = _repo.GetTransaction(transactionId);
        var log = _log.ForContext("TxnId", transactionId).ForContext("Pan", trx?.PanTail ?? "");

        if (trx == null)
            return new TxnOutcome(transactionId, OutcomeKind.Skipped, IsoResult.TXN_FAILED, "", "", "Transaction not found", 0);

        // Re-check just before sending, in case the row changed since it was listed.
        if (!TransactionRepository.IsEligible(trx))
        {
            log.Warning("Skipping {TxnId}: no longer eligible (TxnStatus={TxnStatus}, HostStatus={HostStatus}, ProcessingCode={Pc})",
                transactionId, trx.TxnStatus, trx.HostStatus, trx.ProcessingCode);
            return new TxnOutcome(transactionId, OutcomeKind.Skipped, IsoResult.TXN_FAILED, "", "", "No longer pending", 0);
        }

        log.Information("Processing transaction : {TxnId} (RowId {RowId}, STAN {Stan}, Amount {Amount}, Batch {Batch}, HostRetry {Retry})",
            trx.TransactionId, trx.RowId, trx.Stan, trx.Amount, trx.Batch, trx.HostRetry);
        void S(string m) { Step?.Invoke(m); log.Information(m); }
        void SWarn(string m) { Step?.Invoke(m); log.Warning(m); }
        S($"Read from DB : STAN {trx.Stan}, amount {trx.Amount}, batch {trx.Batch}, host retry {trx.HostRetry}");

        IsoResult ret;
        OfflineSaleResponse? resp = null;
        string detail = "";

        var (pack, narration, buildErr) = BuildRequest(trx, _app);
        log.Debug("Narration data generated : [{Narration}] length {Len}", narration, narration.Length);

        if (pack.Code != IsoResult.TXN_SUCCESS)
        {
            ret = pack.Code;
            detail = buildErr;
            log.Error("Failed to construct the offline sale request : {Error}", buildErr);
            Step?.Invoke($"ISO message build failed : {buildErr}");
        }
        else
        {
            if (_tool.LogIsoMessages)
            {
                log.Debug("Request Sent : {Hex}", pack.MessageHex);
                foreach (var f in pack.Fields)
                    log.Debug("  REQ DE{Field:00} {Prefix}{Value}", f.Field, f.LengthPrefix == "" ? "" : $"[{f.LengthPrefix}] ", f.Display);
            }

            S($"ISO 0220 message built : {pack.Message.Length} bytes");
            var (code, response, commDetail) = await _host.ExchangeAsync(pack.Message, ct, S);
            detail = commDetail;
            if (code != IsoResult.TXN_SUCCESS)
            {
                ret = code;
                SWarn($"Host communication failed : {code} - {commDetail}");
            }
            else
            {
                // Kept before parsing (as pml3app does) so it is stored even when the response is rejected.
                trx.HostRawResponse = Util.Hex.ToHex(response);
                if (_tool.LogIsoMessages) log.Debug("Response Received : {Hex}", trx.HostRawResponse);
                if (commDetail != "") log.Warning(commDetail);

                var parsed = IsoPackager.Parse(IsoDefinitions.SaleOffline, response, pack.PackedValues);
                foreach (var n in parsed.Notes) log.Debug(n);
                if (_tool.LogIsoMessages)
                    foreach (var f in parsed.Fields)
                        log.Debug("  RSP DE{Field:00} {Prefix}{Value}", f.Field, f.LengthPrefix == "" ? "" : $"[{f.LengthPrefix}] ", f.Display);

                ret = parsed.Code;
                if (parsed.Code != IsoResult.TXN_SUCCESS)
                {
                    detail = parsed.Error;
                    SWarn($"Response rejected : {parsed.Code} - {parsed.Error}");
                }
                else
                {
                    resp = OfflineSaleMessage.MapResponse(parsed);
                    S($"Response parsed : MTI {parsed.Mti}, RC {(resp.ResponseCode == "" ? "(none)" : resp.ResponseCode)}, RRN {resp.Rrn}, auth code {resp.AuthCode}");
                }
            }
        }

        // ----- same state changes as processHostOfflineTxn()
        OutcomeKind kind;
        if (ret == IsoResult.TXN_SUCCESS && resp != null)
        {
            trx.HostErrorCategory = "";
            log.Debug("Amount Received : {A}, Stan Received : {S}, Txn Time Received : {T}, Txn Date Received : {D}", resp.Amount, resp.Stan, resp.Time, resp.Date);

            trx.Rrn = resp.Rrn;
            trx.AuthCode = resp.AuthCode;
            trx.HostResultCode = resp.ResponseCode;
            log.Information("RRN Received : {Rrn}, Authcode Received : {Auth}, Response Code Received : {Rc}", resp.Rrn, resp.AuthCode, resp.ResponseCode);

            if (trx.HostResultCode == "00")
            {
                trx.HostStatus = Status.Success;
                trx.HostError = "";
                kind = OutcomeKind.Approved;
                S("Approved by host : HostStatus -> Success");
            }
            else
            {
                kind = OutcomeKind.Declined;
                SWarn($"Not approved (RC {(trx.HostResultCode == "" ? "none" : trx.HostResultCode)}) : left as Pending");
            }
        }
        else
        {
            trx.HostError = IsoDefinitions.ErrorString(ret);
            if (ret is IsoResult.TXN_HOST_CONNECTION_TIMEOUT or IsoResult.TXN_RECEIVE_FROM_HOST_TIMEOUT)
                trx.HostErrorCategory = Status.ErrorCategoryTimeout;
            trx.HostRetry++;
            kind = OutcomeKind.HostError;
            SWarn($"Host error : {trx.HostError}. Left as Pending, host retry -> {trx.HostRetry}");
        }

        int rows = _repo.UpdateHostResponse(trx);
        if (rows != 1)
        {
            log.Error("updateHostResponse : expected 1 row updated, got {Rows}", rows);
            Step?.Invoke($"DB update FAILED : {rows} rows updated");
        }
        else S($"DB updated : HostStatus={trx.HostStatus}, HostResultCode={trx.HostResultCode}, RRN={trx.Rrn}, HostRetry={trx.HostRetry}, HostErrorCategory={trx.HostErrorCategory}");

        return new TxnOutcome(trx.TransactionId, kind, ret, trx.HostResultCode, trx.Rrn,
            kind == OutcomeKind.HostError ? $"{trx.HostError}. {detail}".Trim() : detail, sw.ElapsedMilliseconds);
    }

    private static bool IsConnectivityError(IsoResult r) => r is IsoResult.TXN_HOST_CONNECTION_FAILED or IsoResult.TXN_HOST_CONNECTION_TIMEOUT
        or IsoResult.TXN_RECEIVE_FROM_HOST_TIMEOUT or IsoResult.TXN_SEND_TO_HOST_FAILED or IsoResult.TXN_RECEIVE_FROM_HOST_FAILED;

    private static void Inc(Dictionary<string, int> d, string k) => d[k] = d.GetValueOrDefault(k) + 1;
}
