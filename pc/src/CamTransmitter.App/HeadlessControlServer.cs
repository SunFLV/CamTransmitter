using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;

namespace CamTransmitter.App;

/// <summary>
/// 给 OBS 插件用的极简本地 HTTP 控制口。
///
/// 不用 HttpListener：它要 URLACL，普通用户跑不起来。这里直接监听
/// 127.0.0.1:27186，只解析一行请求 + Content-Length，足够插件用。
/// </summary>
public sealed class HeadlessControlServer : IDisposable
{
    private readonly TcpListener _listener;
    private readonly Func<string, string, string> _handler;
    private readonly CancellationTokenSource _cts = new();
    private bool _disposed;

    public HeadlessControlServer(int port, Func<string, string, string> handler)
    {
        _handler = handler;
        _listener = new TcpListener(IPAddress.Loopback, port);
    }

    public void Start()
    {
        _listener.Start();
        _ = Task.Run(AcceptLoopAsync);
    }

    private async Task AcceptLoopAsync()
    {
        while (!_cts.IsCancellationRequested)
        {
            TcpClient client;
            try
            {
                client = await _listener.AcceptTcpClientAsync(_cts.Token);
            }
            catch (Exception) when (_cts.IsCancellationRequested)
            {
                return;
            }
            catch (Exception)
            {
                continue;
            }

            _ = Task.Run(() => HandleAsync(client));
        }
    }

    private async Task HandleAsync(TcpClient client)
    {
        using (client)
        {
            try
            {
                await using var stream = client.GetStream();
                var header = await ReadHeaderAsync(stream);
                if (header is null) return;

                var lines = header.Split("\r\n", StringSplitOptions.RemoveEmptyEntries);
                var request = lines[0].Split(' ');
                if (request.Length < 2) return;
                var path = request[1];
                var contentLength = 0;
                foreach (var line in lines.Skip(1))
                {
                    var idx = line.IndexOf(':');
                    if (idx > 0 && line[..idx].Trim().Equals("Content-Length", StringComparison.OrdinalIgnoreCase))
                    {
                        int.TryParse(line[(idx + 1)..].Trim(), out contentLength);
                    }
                }

                var body = "";
                if (contentLength > 0)
                {
                    var buf = new byte[contentLength];
                    var read = 0;
                    while (read < contentLength)
                    {
                        var n = await stream.ReadAsync(buf.AsMemory(read, contentLength - read), _cts.Token);
                        if (n == 0) break;
                        read += n;
                    }
                    body = Encoding.UTF8.GetString(buf, 0, read);
                }

                var response = _handler(path, body);
                var bytes = Encoding.UTF8.GetBytes(response);
                var head = $"HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: {bytes.Length}\r\nConnection: close\r\n\r\n";
                await stream.WriteAsync(Encoding.ASCII.GetBytes(head));
                await stream.WriteAsync(bytes);
            }
            catch (Exception)
            {
                // 控制口坏了不该影响采集；插件下一次重试。
            }
        }
    }

    private static async Task<string?> ReadHeaderAsync(Stream stream)
    {
        // 一个字节一个字节读到空行。HTTP 头只有几百字节，慢一点无所谓；
        // 一次性读 4K 会把 body 的前半截吞掉，后面 Content-Length 就对不上了。
        var bytes = new List<byte>(2048);
        var one = new byte[1];
        while (bytes.Count < 8192)
        {
            var n = await stream.ReadAsync(one);
            if (n == 0) return null;
            bytes.Add(one[0]);
            if (bytes.Count >= 4 &&
                bytes[^4] == '\r' && bytes[^3] == '\n' &&
                bytes[^2] == '\r' && bytes[^1] == '\n')
            {
                return Encoding.ASCII.GetString(bytes.ToArray());
            }
        }
        return null;
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        _cts.Cancel();
        _listener.Stop();
        _cts.Dispose();
    }
}
