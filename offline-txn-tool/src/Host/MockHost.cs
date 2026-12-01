using System.Net;
using System.Net.Sockets;
using System.Text;
using Pml3OfflineTool.Iso;
using Pml3OfflineTool.Util;

namespace Pml3OfflineTool.Host;

/// <summary>
/// Minimal 0220 → 0230 host for testing the tool end to end without the real host (command: mock-host).
/// It echoes DE2,3,4,11,12,13,22,25,41 and adds DE37 (RRN), DE38 (auth code) and DE39 (response code).
/// </summary>
public static class MockHost
{
    public static async Task RunAsync(int port, string responseCode, int delayMs, bool noReply, CancellationToken ct)
    {
        var listener = new TcpListener(IPAddress.Any, port);
        listener.Start();
        Console.WriteLine($"Mock host listening on port {port}. Response code {responseCode}{(noReply ? " (no reply mode)" : "")}. Ctrl+C to stop.");
        long rrnSeq = 1;

        try
        {
            while (!ct.IsCancellationRequested)
            {
                var client = await listener.AcceptTcpClientAsync(ct);
                long rrn = rrnSeq++;
                _ = Task.Run(async () =>
                {
                    using (client)
                    {
                        try { await HandleAsync(client, responseCode, delayMs, noReply, rrn, ct); }
                        catch (Exception ex) { Console.WriteLine($"  client error: {ex.Message}"); }
                    }
                }, ct);
            }
        }
        catch (OperationCanceledException) { }
        finally { listener.Stop(); }
    }

    private static async Task HandleAsync(TcpClient client, string rc, int delayMs, bool noReply, long rrnSeq, CancellationToken ct)
    {
        var s = client.GetStream();
        var header = new byte[2];
        await s.ReadExactlyAsync(header, ct);
        var body = new byte[(header[0] << 8) | header[1]];
        await s.ReadExactlyAsync(body, ct);

        var hex = Hex.ToHex(body);
        string tpdu = hex[..10], mti = hex.Substring(10, 4), bm = hex.Substring(14, 16);
        uint b1 = Convert.ToUInt32(bm[..8], 16), b2 = Convert.ToUInt32(bm[8..], 16);

        var raw = new Dictionary<int, string>(); // prefix + data, as received
        var data = new Dictionary<int, string>();
        int pos = 30;
        foreach (var f in IsoDefinitions.FieldsInBitmap(b1, b2))
        {
            int start = pos;
            var r = IsoPackager.ParseSimpleField(IsoDefinitions.Fields[f], hex, ref pos, out _, out var v, out var err);
            if (r != IsoResult.TXN_SUCCESS) { Console.WriteLine($"  cannot parse request field {f}: {err}"); return; }
            raw[f] = hex[start..pos];
            data[f] = v;
        }

        string stan = data.GetValueOrDefault(11, "");
        string narration = Hex.HexToAscii(data.GetValueOrDefault(63, ""));
        Console.WriteLine($"  {mti} STAN {stan} amount {data.GetValueOrDefault(4, "")} TID '{Hex.HexToAscii(data.GetValueOrDefault(41, ""))}' DE63 '{narration}'");

        if (delayMs > 0) await Task.Delay(delayMs, ct);
        if (noReply) { await Task.Delay(Timeout.Infinite, ct); return; }

        // response TPDU: swap destination / source
        string respTpdu = tpdu[..2] + tpdu.Substring(6, 4) + tpdu.Substring(2, 4);
        var sb = new StringBuilder();
        sb.Append(respTpdu).Append("0230").Append(Hex.ToHex(IsoPackager.BitmapBytes(IsoDefinitions.SaleOffline.Res1To32, IsoDefinitions.SaleOffline.Res33To64)));
        foreach (var f in new[] { 2, 3, 4, 11, 12, 13, 22, 25 }) sb.Append(raw.GetValueOrDefault(f, ""));
        sb.Append(Hex.AsciiToHex(rrnSeq.ToString("D12")));
        sb.Append(Hex.AsciiToHex(rc == "00" ? rrnSeq.ToString("D6") : "000000"));
        sb.Append(Hex.AsciiToHex(rc.PadLeft(2, '0')[..2]));
        sb.Append(raw.GetValueOrDefault(41, ""));

        var respHex = sb.ToString();
        var msg = Hex.FromHex((respHex.Length / 2).ToString("X4") + respHex)!;
        await s.WriteAsync(msg, ct);
        Console.WriteLine($"  replied 0230 RC {rc} RRN {rrnSeq:D12}");
    }
}
