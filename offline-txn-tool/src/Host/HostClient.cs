using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using Pml3OfflineTool.Iso;

namespace Pml3OfflineTool.Host;

/// <summary>
/// Port of pml3app ISO/comms.c process_with_host(): one TCP connection per transaction
/// (connect → send → receive → close). The whole exchange shares one timeout, like the C code.
/// Unlike the single recv() in C, the response is read using its 2 byte length header so a
/// fragmented TCP response is still read completely.
/// </summary>
public sealed class HostClient
{
    private readonly string _host;
    private readonly int _port;
    private readonly int _timeoutSec;

    public HostClient(string host, int port, int timeoutSec)
    {
        _host = host;
        _port = port;
        _timeoutSec = timeoutSec;
    }

    public string Endpoint => $"{_host}:{_port}";

    public async Task<(IsoResult Code, byte[] Response, string Detail)> ExchangeAsync(byte[] request, CancellationToken ct, Action<string>? step = null)
    {
        var sw = Stopwatch.StartNew();
        step?.Invoke($"Connecting to host {Endpoint} (timeout {_timeoutSec}s) ...");
        using var client = new TcpClient(AddressFamily.InterNetwork) { NoDelay = true };

        // connect_to_host
        try
        {
            using var cts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            cts.CancelAfter(TimeSpan.FromSeconds(_timeoutSec));
            if (IPAddress.TryParse(_host, out var ip))
                await client.ConnectAsync(ip, _port, cts.Token);
            else
                await client.ConnectAsync(_host, _port, cts.Token);
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            return (IsoResult.TXN_HOST_CONNECTION_TIMEOUT, Array.Empty<byte>(), $"Unable to connect to host {Endpoint} : Timeout after {_timeoutSec}s");
        }
        catch (SocketException ex)
        {
            return (IsoResult.TXN_HOST_CONNECTION_FAILED, Array.Empty<byte>(), $"Connect to host {Endpoint} failed: {ex.SocketErrorCode} ({ex.Message})");
        }

        step?.Invoke($"Connected to host in {sw.ElapsedMilliseconds} ms");
        var stream = client.GetStream();

        // send_to_host
        try
        {
            await stream.WriteAsync(request, ct);
            await stream.FlushAsync(ct);
        }
        catch (Exception ex) when (ex is IOException or SocketException)
        {
            return (IsoResult.TXN_SEND_TO_HOST_FAILED, Array.Empty<byte>(), $"Send Failed: {ex.Message}");
        }

        // receive_from_host with the remaining time (C: timeout - elapsed seconds)
        int remainingMs = Math.Max(1000, _timeoutSec * 1000 - (int)sw.ElapsedMilliseconds);
        step?.Invoke($"Message pushed to host : {request.Length} bytes. Waiting for response (up to {remainingMs / 1000.0:0.#}s) ...");
        var waitStart = sw.ElapsedMilliseconds;
        using var rcts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        rcts.CancelAfter(remainingMs);
        try
        {
            var header = new byte[2];
            int got = await ReadAtMostAsync(stream, header, rcts.Token);
            if (got == 0)
                return (IsoResult.TXN_SUCCESS, Array.Empty<byte>(), "Host closed the connection without data");
            if (got < 2)
                return (IsoResult.TXN_SUCCESS, header[..got], "Host closed the connection after 1 byte");

            int bodyLen = (header[0] << 8) | header[1];
            var buffer = new byte[2 + bodyLen];
            header.CopyTo(buffer, 0);
            int body = await ReadAtMostAsync(stream, buffer.AsMemory(2), rcts.Token);
            step?.Invoke($"Response received from host : {2 + body} bytes in {sw.ElapsedMilliseconds - waitStart} ms");
            // Short read (host closed early) is passed on; the parser reports it as corrupted data like C does.
            return (IsoResult.TXN_SUCCESS, buffer[..(2 + body)], body < bodyLen ? $"Short response: {body}/{bodyLen} bytes" : "");
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            return (IsoResult.TXN_RECEIVE_FROM_HOST_TIMEOUT, Array.Empty<byte>(), $"Unable receive from host : Timeout after {remainingMs / 1000.0:0.#}s");
        }
        catch (Exception ex) when (ex is IOException or SocketException)
        {
            return (IsoResult.TXN_RECEIVE_FROM_HOST_FAILED, Array.Empty<byte>(), $"Receive failed: {ex.Message}");
        }
    }

    private static async Task<int> ReadAtMostAsync(NetworkStream s, Memory<byte> buf, CancellationToken ct)
    {
        int total = 0;
        while (total < buf.Length)
        {
            int n = await s.ReadAsync(buf[total..], ct);
            if (n == 0) break;
            total += n;
        }
        return total;
    }
}
