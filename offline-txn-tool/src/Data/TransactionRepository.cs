using System.Globalization;
using System.Text.Json;
using Microsoft.Data.Sqlite;

namespace Pml3OfflineTool.Data;

public sealed class DbSummary
{
    public long TotalRows { get; init; }
    public long EligiblePending { get; init; }
    public double EligiblePendingAmount { get; init; }
    public long HostSuccess { get; init; }
    public long HostFailure { get; init; }
    public long HostPendingAll { get; init; }
    public long TxnFailure { get; init; }
    public long ReversalPending { get; init; }
}

/// <summary>
/// All DB access. The schema is never changed: only SELECTs and the same UPDATE pml3app updateHostResponse() runs
/// (plus HostRawResponse when the DB already has that column).
/// </summary>
public sealed class TransactionRepository : IDisposable
{
    /// <summary>pml3app getOfflinePendingTrxCount / processHostPendingTransactions filter.</summary>
    public const string EligibleWhere = "HostStatus = 'Pending' and ProcessingCode = '000000' and TxnStatus = 'Success'";

    private static readonly string[] RequiredColumns =
    {
        "ID", "TransactionId", "TrxType", "ProcessingCode", "Stan", "Batch", "Amount", "Time", "Date", "MaskedPan",
        "ICCData", "ICCDataLen", "KSN", "PanEncrypted", "TxnStatus", "HostStatus", "HostRetry", "RRN", "AuthCode",
        "HostResultCode", "HostError", "HostErrorCategory",
    };

    private readonly SqliteConnection _conn;
    public string Path { get; }
    public HashSet<string> Columns { get; }
    public List<string> MissingOptional { get; } = new();

    /// <summary>True when the DB has the HostRawResponse column (added by newer pml3app builds).</summary>
    public bool HasHostRawResponse => Columns.Contains("HostRawResponse");

    private TransactionRepository(string path, SqliteConnection conn, HashSet<string> columns)
    {
        Path = path;
        _conn = conn;
        Columns = columns;
    }

    public static TransactionRepository Open(string path)
    {
        if (!File.Exists(path)) throw new FileNotFoundException($"DB file not found: {path}");

        var cs = new SqliteConnectionStringBuilder
        {
            DataSource = path,
            Mode = SqliteOpenMode.ReadWrite,   // never create a new DB by mistake
            Pooling = false,                   // release the file as soon as the tool closes it
            DefaultTimeout = 30,
        }.ToString();

        var conn = new SqliteConnection(cs);
        conn.Open();
        using (var pragma = conn.CreateCommand())
        {
            pragma.CommandText = "PRAGMA busy_timeout = 10000;";
            pragma.ExecuteNonQuery();
        }

        var cols = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        using (var cmd = conn.CreateCommand())
        {
            cmd.CommandText = "PRAGMA table_info(Transactions);";
            using var r = cmd.ExecuteReader();
            while (r.Read()) cols.Add(r.GetString(1));
        }
        if (cols.Count == 0)
        {
            conn.Dispose();
            throw new InvalidDataException("The DB has no 'Transactions' table. Is this the pml3app trxdata-pml3.db?");
        }
        var missing = RequiredColumns.Where(c => !cols.Contains(c)).ToList();
        if (missing.Count > 0)
        {
            conn.Dispose();
            throw new InvalidDataException("Transactions table is missing required columns: " + string.Join(", ", missing));
        }

        var repo = new TransactionRepository(path, conn, cols);
        foreach (var opt in new[] { "AcqTransactionId", "AcqUniqueTransactionId", "ReversalStatus", "Year" })
            if (!cols.Contains(opt)) repo.MissingOptional.Add(opt);
        return repo;
    }

    // ------------------------------------------------------------------ summary

    public long CountEligiblePending() => Scalar<long>($"SELECT count(*) FROM Transactions WHERE {EligibleWhere}");

    public DbSummary GetSummary()
    {
        return new DbSummary
        {
            TotalRows = Scalar<long>("SELECT count(*) FROM Transactions"),
            EligiblePending = CountEligiblePending(),
            EligiblePendingAmount = Scalar<double>($"SELECT IFNULL(sum(CAST(Amount AS REAL)),0)/100.0 FROM Transactions WHERE {EligibleWhere}"),
            HostSuccess = Scalar<long>("SELECT count(*) FROM Transactions WHERE HostStatus = 'Success'"),
            HostFailure = Scalar<long>("SELECT count(*) FROM Transactions WHERE HostStatus = 'Failure'"),
            HostPendingAll = Scalar<long>("SELECT count(*) FROM Transactions WHERE HostStatus = 'Pending'"),
            TxnFailure = Scalar<long>("SELECT count(*) FROM Transactions WHERE TxnStatus = 'Failure'"),
            ReversalPending = Columns.Contains("ReversalStatus")
                ? Scalar<long>("SELECT count(*) FROM Transactions WHERE ReversalStatus = 'Pending'") : 0,
        };
    }

    // ------------------------------------------------------------------ offline processing

    /// <summary>Next page of eligible pending transactions after <paramref name="afterRowId"/>, oldest first.</summary>
    public List<(string TransactionId, long RowId)> GetEligiblePendingPage(long afterRowId, int limit)
    {
        var list = new List<(string, long)>();
        using var cmd = _conn.CreateCommand();
        cmd.CommandText = $"SELECT TransactionId, RowId FROM Transactions WHERE {EligibleWhere} and RowId > $after ORDER BY RowId ASC LIMIT $limit";
        cmd.Parameters.AddWithValue("$after", afterRowId);
        cmd.Parameters.AddWithValue("$limit", limit);
        using var r = cmd.ExecuteReader();
        while (r.Read()) list.Add((r.GetString(0), r.GetInt64(1)));
        return list;
    }

    public TransactionRow? GetTransaction(string transactionId)
    {
        using var cmd = _conn.CreateCommand();
        cmd.CommandText = "SELECT * FROM Transactions WHERE TransactionId = $id";
        cmd.Parameters.AddWithValue("$id", transactionId);
        using var r = cmd.ExecuteReader();
        if (!r.Read()) return null;

        return new TransactionRow
        {
            RowId = Long(r, "ID"),
            TransactionId = Str(r, "TransactionId"),
            TrxType = Str(r, "TrxType"),
            ProcessingCode = Str(r, "ProcessingCode"),
            Stan = Str(r, "Stan"),
            Batch = (int)Long(r, "Batch"),
            Amount = Str(r, "Amount"),
            Time = Str(r, "Time"),
            Date = Str(r, "Date"),
            Year = Str(r, "Year"),
            MaskedPan = Str(r, "MaskedPan"),
            Ksn = Str(r, "KSN"),
            PanEncrypted = Str(r, "PanEncrypted"),
            IccData = Str(r, "ICCData"),
            IccDataLen = (int)Long(r, "ICCDataLen"),
            AcqTransactionId = Str(r, "AcqTransactionId"),
            AcqUniqueTransactionId = Str(r, "AcqUniqueTransactionId"),
            TxnStatus = Str(r, "TxnStatus"),
            HostStatus = Str(r, "HostStatus"),
            HostRetry = (int)Long(r, "HostRetry"),
            HostError = Str(r, "HostError"),
            HostErrorCategory = Str(r, "HostErrorCategory"),
            Rrn = Str(r, "RRN"),
            AuthCode = Str(r, "AuthCode"),
            HostResultCode = Str(r, "HostResultCode"),
        };
    }

    public static bool IsEligible(TransactionRow t) =>
        t.HostStatus == Status.Pending && t.ProcessingCode == "000000" && t.TxnStatus == Status.Success;

    /// <summary>
    /// Same columns as pml3app updateHostResponse(). UpdateAmount and ReversalStatus are written back unchanged by
    /// pml3app, so they are not touched here. HostRawResponse is written in the same statement (as pml3app
    /// updateHostRawResponse() does) when the column exists and a response was received; otherwise it is left as it is.
    /// </summary>
    public int UpdateHostResponse(TransactionRow t)
    {
        bool writeRaw = HasHostRawResponse && !string.IsNullOrEmpty(t.HostRawResponse);
        using var cmd = _conn.CreateCommand();
        cmd.CommandText =
            "UPDATE Transactions SET RRN = $rrn, AuthCode = $auth, HostResultCode = $rc, HostStatus = $hs, " +
            "HostError = $he, HostRetry = $retry, HostErrorCategory = $cat" +
            (writeRaw ? ", HostRawResponse = $raw" : "") +
            " WHERE TransactionId = $id";
        if (writeRaw) cmd.Parameters.AddWithValue("$raw", t.HostRawResponse);
        cmd.Parameters.AddWithValue("$rrn", t.Rrn);
        cmd.Parameters.AddWithValue("$auth", t.AuthCode);
        cmd.Parameters.AddWithValue("$rc", t.HostResultCode);
        cmd.Parameters.AddWithValue("$hs", t.HostStatus);
        cmd.Parameters.AddWithValue("$he", t.HostError);
        cmd.Parameters.AddWithValue("$retry", t.HostRetry);
        cmd.Parameters.AddWithValue("$cat", t.HostErrorCategory);
        cmd.Parameters.AddWithValue("$id", t.TransactionId);
        return cmd.ExecuteNonQuery();
    }

    public void Backup(string destinationPath)
    {
        Directory.CreateDirectory(System.IO.Path.GetDirectoryName(destinationPath)!);
        using var dest = new SqliteConnection(new SqliteConnectionStringBuilder { DataSource = destinationPath, Pooling = false }.ToString());
        dest.Open();
        _conn.BackupDatabase(dest);
    }

    // ------------------------------------------------------------------ export

    public static readonly string[] ExportFilters = { "pending", "host-success", "host-failure", "host-pending-all", "txn-failure", "reversal-pending", "all" };

    public static string FilterWhere(string filter) => filter.ToLowerInvariant() switch
    {
        "pending" => EligibleWhere,
        "host-success" => "HostStatus = 'Success'",
        "host-failure" => "HostStatus = 'Failure'",
        "host-pending-all" => "HostStatus = 'Pending'",
        "txn-failure" => "TxnStatus = 'Failure'",
        "reversal-pending" => "ReversalStatus = 'Pending'",
        "all" => "1 = 1",
        _ => throw new ArgumentException($"Unknown filter '{filter}'. Use one of: {string.Join(", ", ExportFilters)} or id:<TransactionId>"),
    };

    /// <summary>Writes matching rows as a JSON array (all columns by name). Returns the number of rows written.</summary>
    public long ExportJson(Utf8JsonWriter w, string filter, long limit)
    {
        using var cmd = _conn.CreateCommand();
        if (filter.StartsWith("id:", StringComparison.OrdinalIgnoreCase))
        {
            cmd.CommandText = "SELECT * FROM Transactions WHERE TransactionId = $id";
            cmd.Parameters.AddWithValue("$id", filter[3..].Trim());
        }
        else
        {
            cmd.CommandText = $"SELECT * FROM Transactions WHERE {FilterWhere(filter)} ORDER BY RowId ASC" + (limit > 0 ? " LIMIT $limit" : "");
            if (limit > 0) cmd.Parameters.AddWithValue("$limit", limit);
        }

        using var r = cmd.ExecuteReader();
        long n = 0;
        w.WriteStartArray();
        while (r.Read())
        {
            w.WriteStartObject();
            for (int i = 0; i < r.FieldCount; i++)
            {
                var name = r.GetName(i);
                if (r.IsDBNull(i)) { w.WriteNull(name); continue; }
                switch (r.GetValue(i))
                {
                    case long l: w.WriteNumber(name, l); break;
                    case double d: w.WriteNumber(name, d); break;
                    case byte[] b: w.WriteString(name, Convert.ToHexString(b)); break;
                    case var v: w.WriteString(name, Convert.ToString(v, CultureInfo.InvariantCulture)); break;
                }
            }
            w.WriteEndObject();
            n++;
        }
        w.WriteEndArray();
        return n;
    }

    // ------------------------------------------------------------------ helpers

    private T Scalar<T>(string sql)
    {
        using var cmd = _conn.CreateCommand();
        cmd.CommandText = sql;
        var v = cmd.ExecuteScalar();
        if (v == null || v is DBNull) return default!;
        return (T)Convert.ChangeType(v, typeof(T), CultureInfo.InvariantCulture);
    }

    private static string Str(SqliteDataReader r, string col)
    {
        int i = Ordinal(r, col);
        if (i < 0 || r.IsDBNull(i)) return "";
        return Convert.ToString(r.GetValue(i), CultureInfo.InvariantCulture) ?? "";
    }

    private static long Long(SqliteDataReader r, string col)
    {
        int i = Ordinal(r, col);
        if (i < 0 || r.IsDBNull(i)) return 0;
        var v = r.GetValue(i);
        return v switch
        {
            long l => l,
            double d => (long)d,
            string s when long.TryParse(s.Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out var p) => p,
            _ => 0,
        };
    }

    private static int Ordinal(SqliteDataReader r, string col)
    {
        for (int i = 0; i < r.FieldCount; i++)
            if (string.Equals(r.GetName(i), col, StringComparison.OrdinalIgnoreCase)) return i;
        return -1;
    }

    public void Dispose() => _conn.Dispose();
}
