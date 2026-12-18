# HX-05: local sender video telemetry candidate (V1)

This prototype is not part of the active libomtnet pin. Apply libomtnet-v1.patch to a
separate clone at d7d924526528b5c2fbc1251891eea508d6fffbe9. Apply loopback-v1.patch
in a copy of the OMT-HX tree containing the HX-02 harness; run:

    dotnet run --project tests/transport-backpressure/TransportBackpressure.csproj --artifacts-path build/hx05-test -c Release -p:OmtSourceDir=<absolute candidate src path>

Snapshots use process-local connection IDs only, not addresses. Rows are best-effort
over the current connected video channels, with current Full/Preview classification
and cumulative connection-lifetime counters. A class switch does not reset a row;
a reconnect gives a new ID. Queued means accepted by the sender's async socket path,
not delivered or decoded. Rejected counts video excluded by the size limit or a
full send pool; it is not a network loss counter and does not include exceptions.
No ABI, protocol, installed binaries, dependency pin or bitrate policy change.
