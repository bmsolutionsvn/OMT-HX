# HX-02 loopback transport fixture

Run from the OMT-HX root with the .NET 10 SDK and initialized submodules:

```powershell
dotnet run --project tests/transport-backpressure/TransportBackpressure.csproj --artifacts-path build/hx02-dotnet -c Release
```

The test compiles the pinned managed libomtnet sources, sends synthetic 128 KiB tagged payloads at 30 fps on loopback, and compares one non-reading TCP video subscriber against a healthy reader. It exercises a stalled full receiver in both connection orders and a stalled preview receiver beside a healthy full receiver. It records sender-visible drops and partial fan-out, then replaces each stalled connection and verifies both readers. In the pinned fork, sender-visible video drops describe the first video channel, not the total. It does not decode video, exercise the C++ bitrate governor, verify decoded preview quality or audio, or impose a production quality threshold. No external destination or network impairment tool is used.
