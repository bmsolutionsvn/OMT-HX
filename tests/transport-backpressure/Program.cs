using System;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Threading;
using libomtnet;

// Transport only: synthetic tagged payloads are never passed to a codec.
const int Fps = 30, Size = 128 * 1024, WindowFrames = 30;
var storage = Path.Combine(Path.GetTempPath(), "omthx-backpressure-" + Environment.ProcessId);
Directory.CreateDirectory(storage);
Environment.SetEnvironmentVariable("OMT_STORAGE_PATH", storage);
Run(slowFirst: true);
Run(slowFirst: false);
Run(slowFirst: true, slowPreview: true);
Console.WriteLine("PASS: real TCP backpressure isolated at transport level; first-channel statistics verified.");

static void Require(bool ok, string message)
{
    if (!ok) throw new InvalidOperationException(message);
}

static void WaitFor(Func<bool> condition, string failure)
{
    Require(SpinWait.SpinUntil(condition, TimeSpan.FromSeconds(5)), failure);
}

static TcpClient ConnectStalled(int port, bool preview=false)
{
    var socket = new TcpClient(AddressFamily.InterNetwork) { ReceiveBufferSize = 4096, SendTimeout = 3000 };
    try
    {
        socket.ConnectAsync(IPAddress.Loopback, port).WaitAsync(TimeSpan.FromSeconds(3)).GetAwaiter().GetResult();
        // Use the fork's own serialization, then never read from this socket.
        void SendMetadata(string metadata)
        {
            using var frame = new OMTFrame(OMTFrameType.Metadata, OMTBuffer.FromMetadata(metadata));
            var wire = new byte[frame.Length];
            frame.WriteHeaderTo(wire, 0, wire.Length);
            frame.WriteDataTo(wire, 0, frame.HeaderLength, wire.Length - frame.HeaderLength);
            socket.GetStream().Write(wire);
        }
        if (preview) SendMetadata(OMTMetadataConstants.CHANNEL_PREVIEW_VIDEO_ON);
        SendMetadata(OMTMetadataConstants.CHANNEL_SUBSCRIBE_VIDEO);
        return socket;
    }
    catch
    {
        socket.Dispose();
        throw;
    }
}

void Run(bool slowFirst, bool slowPreview = false)
{
    using var tx = new OMTSend("omthx-test-backpressure-" + (slowFirst ? "first" : "last"), OMTQuality.Default);
    tx.PreviewRunning = slowPreview;
    var address = $"omt://127.0.0.1:{tx.Port}";
    var rows = new OMTConnectionStats[2];
    unsafe void Snapshot(int expected)
    {
        fixed (OMTConnectionStats* p = rows)
            Require(tx.GetVideoConnections((IntPtr)p, rows.Length) == expected, "unexpected video connection count");
    }
    int StalledCount() => slowPreview ? tx.PreviewConnections : tx.FullConnections;
    using var slow = slowFirst ? ConnectStalled(tx.Port, slowPreview) : null;
    // Identify the first subscriber while it is alone. Snapshot order need not match connection order.
    if (slowFirst)
    {
        WaitFor(() => StalledCount() == 1, "first stalled socket did not subscribe");
        Snapshot(1);
    }
    using var healthy = new OMTReceive(address, OMTFrameType.Video, OMTPreferredVideoFormat.UYVYorBGRA,
        OMTReceiveFlags.CompressedOnly);
    WaitFor(() => tx.FullConnections == (slowFirst && !slowPreview ? 2 : 1), "healthy receiver did not subscribe");
    if (!slowFirst) Snapshot(1);
    long firstId = rows[0].Id;
    var payload = new byte[Size];
    var pinned = GCHandle.Alloc(payload, GCHandleType.Pinned);
    try
    {
        var frame = new OMTMediaFrame
        {
            Type = OMTFrameType.Video, Codec = (int)OMTCodec.H264, Width = 1280, Height = 720,
            FrameRateN = Fps, FrameRateD = 1, AspectRatio = 16f / 9f,
            Data = pinned.AddrOfPinnedObject(), DataLength = Size
        };
        OMTMediaFrame received = default;
        int acceptedOne = 0;
        var stopwatch = Stopwatch.StartNew();
        long sent = 0;
        int Pump(int frames, out int partial, OMTReceive second = null)
        {
            var start = stopwatch.Elapsed;
            int firstMatches = 0, secondMatches = 0;
            partial = 0;
            for (int i = 0; i < frames; ++i)
            {
                while (stopwatch.Elapsed < start + TimeSpan.FromSeconds(i / (double)Fps))
                    Thread.Sleep(1);
                frame.Timestamp = 10_000_000 + ++sent * (10_000_000 / Fps);
                int previewBytes = -1;
                if (slowPreview)
                {
                    frame.Flags = OMTVideoFlags.Preview;
                    previewBytes = tx.Send(frame);
                    frame.Flags = 0;
                }
                int bytes = tx.Send(frame);
                if (bytes > 0 && (acceptedOne == 0 || bytes < acceptedOne)) acceptedOne = bytes;
                if (slowPreview ? previewBytes == 0 : acceptedOne > 0 && bytes < 2 * acceptedOne) ++partial;
                if (ReadCurrent(healthy, frame.Timestamp, false)) ++firstMatches;
                if (second != null && ReadCurrent(second, frame.Timestamp, slowPreview)) ++secondMatches;
            }
            if (second != null) Require(secondMatches >= frames * 9 / 10, "returning receiver did not recover");
            return firstMatches;
        }
        bool ReadCurrent(OMTReceive receiver, long timestamp, bool expectPreview)
        {
            var until = stopwatch.Elapsed + TimeSpan.FromMilliseconds(12);
            while (stopwatch.Elapsed < until && receiver.Receive(OMTFrameType.Video, 3, ref received))
            {
                if (received.Timestamp == timestamp && received.CompressedLength == Size)
                    return received.Flags.HasFlag(OMTVideoFlags.Preview) == expectPreview;
            }
            return false;
        }

        if (!slowFirst)
        {
            Require(Pump(WindowFrames, out _) >= 27, "healthy baseline did not sustain the test load");
            Require(tx.GetVideoStatistics().FramesDropped == 0, "healthy baseline dropped at the sender");
        }
        using var slowLast = slowFirst ? null : ConnectStalled(tx.Port);
        WaitFor(() => tx.FullConnections == (slowPreview ? 1 : 2) &&
            (!slowPreview || tx.PreviewConnections == 1), "stalled and healthy receivers not both subscribed");
        Pump(WindowFrames, out _); // fill the real OS socket and sender's async queue
        int reducedFanout = 0;
        for (int w = 0; w < 3; ++w)
        {
            var healthyCount = Pump(WindowFrames, out int partial);
            reducedFanout += partial;
            Console.WriteLine($"slowFirst={slowFirst}, slowPreview={slowPreview}, window {w + 1}: healthy={healthyCount}/{WindowFrames}, partial fanout={partial}");
            Require(healthyCount >= 27, "healthy receiver stalled during backpressure");
        }
        Require(reducedFanout >= WindowFrames, "real socket did not exert enough send-side pressure");
        Snapshot(2);
        int first = rows[0].Id == firstId ? 0 : 1;
        Require(rows[first].Id == firstId && rows[1 - first].Id != firstId, "expected one row for the first subscriber");
        int stalledIndex = slowFirst ? first : 1 - first;
        var stalled = rows[stalledIndex];
        var reading = rows[1 - stalledIndex];
        Console.WriteLine($"slowFirst={slowFirst}, slowPreview={slowPreview}: stalled drops={stalled.FramesDropped}, healthy drops={reading.FramesDropped}");
        Require(stalled.Preview == (slowPreview ? 1 : 0) && reading.Preview == 0, "wrong video connection class");
        Require(stalled.FramesDropped > 0, "stalled connection did not report drops");
        Require(reading.FramesDropped == 0, "healthy connection reported drops");
        var drops = tx.GetVideoStatistics().FramesDropped;
        Console.WriteLine($"slowFirst={slowFirst}, slowPreview={slowPreview}: sender visible drops={drops}, one-channel bytes={acceptedOne}");
        Require(slowFirst ? drops > 0 : drops == 0, "sender statistics no longer describe just the first channel");

        (slow ?? slowLast).Dispose();
        WaitFor(() => tx.FullConnections == 1 && tx.PreviewConnections == 0, "closed stalled receiver was not removed");
        using var resumed = new OMTReceive(address, OMTFrameType.Video, OMTPreferredVideoFormat.UYVYorBGRA,
            OMTReceiveFlags.CompressedOnly | (slowPreview ? OMTReceiveFlags.Preview : OMTReceiveFlags.None));
        WaitFor(() => tx.FullConnections == (slowPreview ? 1 : 2) &&
            (!slowPreview || tx.PreviewConnections == 1), "returning receiver did not subscribe");
        Require(Pump(WindowFrames, out _, resumed) >= 27, "healthy receiver did not sustain recovery window");
        if (slowPreview)
        {
            // With both receivers reading, the full frame goes to one, then to both as soon as preview stops.
            frame.Timestamp += 10_000_000 / Fps;
            Require(tx.Send(frame) == acceptedOne, "full frame reached the running preview stream");
            tx.PreviewRunning = false;
            frame.Timestamp += 10_000_000 / Fps;
            Require(tx.Send(frame) == 2 * acceptedOne, "preview receiver did not fall back to the full stream");
        }
    }
    finally
    {
        pinned.Free();
    }
}
