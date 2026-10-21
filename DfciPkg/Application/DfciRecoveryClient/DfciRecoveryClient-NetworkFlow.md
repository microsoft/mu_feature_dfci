# DfciRecoveryClient Network Flow

`DfciRecoveryClient.c` is a standalone UEFI Shell application that exercises the
DFCI recovery wire protocol using command-line parameters and/or a config file.
It deliberately does **not** use DFCI protocols, settings providers, enrolled
identities, or packet-application services. It captures the server exchange to
artifacts on disk and mirrors the request/response logic of the in-firmware
`DfciRequest.c` (`DfciMainLogic`).

## Stages

### 1. Startup and configuration (`DfciRecoveryClientEntry`)
1. `ShellInitialize`.
2. `ParseCommandLine` — merges a `--config` file (if any) with individual CLI
   overrides (`--bootstrap-url`, `--recovery-url`, `--tenant-id`, TLS options,
   `--output-dir`, `--timeout`, etc.).
3. Create/open the `--output-dir` and open `events.jsonl` for structured logging.
4. `InstallTlsConfiguration` — saves the existing cipher-list and TLS CA-cert
   variables, installs the caller-supplied cipher list, and, when
   `--https-ca-cert`/`https_ca_cert` is set, installs that CA cert and keeps a
   copy for the recovery phase.
5. `StartNetworking` — calls `BootManagerPolicy->ConnectDeviceClass(Network)`,
   which installs `gMsNetworkDelayProtocolGuid` and runs ConnectAll so the
   network drivers bind. The client must not install the guard itself first:
   the platform policy skips ConnectAll when the guard already exists. If the
   policy protocol is missing, the client installs the guard and recursively
   connects all handles.
6. `LocateHandleBuffer` for `gEfiHttpServiceBindingProtocolGuid` — enumerate NICs.

### 2. Per-NIC processing (`RunClientOnNic`)
For each NIC (until success **or** the server was reached):
1. `WaitForIpv4Mapping` — poll for a DHCP-assigned IPv4 address.
2. `CreateHttpSession` — create the HTTP child and configure it.
3. **Bootstrap phase**: `BuildJson(Bootstrap=TRUE)` → `RunAsyncPhase("bootstrap", BootstrapUrl)`.
4. `ApplyBootstrapSettings` — first decode `TransitionPacket1` and
   `TransitionPacket2` in order, validate their version-2 MSPA structure and
   configured device targets (empty targets are wildcards), and update the
   in-memory owner SHA-1 thumbprint for owner-certificate replacements. This
   also runs when `SettingsPacket` is null/absent; invalid or mistargeted
   transitions stop recovery. Then decode the `SettingsPacket`, structurally parse the
   XML (signature **not** trusted), write artifacts, stage any
   `Dfci.HttpsCert.Binary` CA cert for recovery (replacing the input cert), and
   update the in-memory config URLs
   (recovery/bootstrap URL, tenant, registration id).
5. If either transition changed the in-memory config, recreate the HTTP session
   and repeat steps 3-4 with the updated config until a pass has no
   transition-driven changes. Repeated identical owner certificates are no-ops
   (case-insensitive thumbprint comparison). Allow at most five passes, including
   the initial exchange. If the fifth still changes configuration, log an error
   and return `EFI_ABORTED` without recovery. Errors stop the run. Numbered
   request/response artifacts preserve each bootstrap exchange.
6. If no recovery URL is available after bootstrap stabilizes → error out.
7. Tear down the HTTP session, then `InstallRecoveryCaCertificate` sets
   `TlsCaCertificate` from the bootstrap cert, or else the input cert. If
   neither exists, stop with `EFI_NOT_FOUND` before any recovery request.
   Then recreate the HTTP session so TLS loads that CA.
8. **Recovery phase**: `BuildJson(Bootstrap=FALSE)` → `RunAsyncPhase("recovery", RecoveryUrl)`.
   The recovery packet is captured to disk only — no DFCI state is read or modified.

### 3. Asynchronous request pattern (`RunAsyncPhase`)
This mirrors `ProcessAsyncRequest` in `DfciRequest.c`:
1. **POST** the request body. Retry on HTTP `429 Too Many Requests` (up to 6
   attempts), honoring the `Retry-After` header clamped to 1..24 seconds.
2. The response must be `202 Accepted`; anything else is a protocol error.
3. Once `202` is received, set `ServerReached = TRUE` so the entry point does not
   try further NICs even if later steps fail (matches `DoneProcessing`).
4. Read the `Location` header (the poll URL).
5. **Poll loop** (up to 60 iterations): `GET` the poll URL.
   - `200 OK` → done; return the response body.
   - `202` or `429` → wait (`Retry-After` clamped 1..24s) and retry.
   - anything else → protocol error.

### 4. Cleanup (`DfciRecoveryClientEntry`)
1. `RestoreVariable` for the TLS CA cert and cipher-list variables.
2. Close `events.jsonl` and free the parsed config.

## Mermaid flow chart

```mermaid
flowchart TD
    Start([DfciRecoveryClientEntry]) --> Init[ShellInitialize]
    Init --> Parse[ParseCommandLine\nconfig file + CLI overrides]
    Parse --> OutDir[Create/open output dir\nopen events.jsonl]
    OutDir --> Tls[InstallTlsConfiguration\nsave + set cipher list & CA cert]
    Tls --> Connect[StartNetworking\nBootManagerPolicy ConnectDeviceClass Network\ninstalls delay guard + ConnectAll]
    Connect --> Nics[LocateHandleBuffer\nHTTP ServiceBinding NICs]
    Nics --> NicFound{NIC handles\nfound?}
    NicFound -- No --> Restore
    NicFound -- Yes --> Loop{For each NIC}

    Loop --> RunNic[RunClientOnNic]
    RunNic --> WaitIp[WaitForIpv4Mapping]
    WaitIp --> Session1[CreateHttpSession]
    Session1 --> BJson1[BuildJson Bootstrap=TRUE]
    BJson1 --> BPhase[RunAsyncPhase 'bootstrap'\nBootstrapUrl]

    BPhase --> Post1[POST body]
    Post1 --> Post1Status{HTTP status?}
    Post1Status -- 429 --> Post1Retry[Wait Retry-After 1..24s\nmax 6 attempts]
    Post1Retry --> Post1
    Post1Status -- other --> PhaseErr[[Protocol error]]
    Post1Status -- 202 --> SetReached[ServerReached = TRUE]
    SetReached --> Loc{Location header?}
    Loc -- No --> PhaseErr
    Loc -- Yes --> Poll[GET poll URL\nup to 60 times]
    Poll --> PollStatus{HTTP status?}
    PollStatus -- 202/429 --> PollWait[Wait Retry-After 1..24s]
    PollWait --> Poll
    PollStatus -- other --> PhaseErr
    PollStatus -- 200 --> ApplyBoot[ApplyBootstrapSettings\nvalidate transitions, update owner thumbprint,\napply XML, stage TLS CA cert, update URLs]

    ApplyBoot --> TransitionChanged{Transition changed\nconfiguration?}
    TransitionChanged -- Yes --> BootstrapSession[Destroy + CreateHttpSession]
    BootstrapSession --> BJson1
    TransitionChanged -- No --> HasRecovery{Recovery URL\navailable?}
    HasRecovery -- No --> NicEnd
    HasRecovery -- Yes --> ReSession[DestroyHttpSession]
    ReSession --> SetCa{InstallRecoveryCaCertificate\nbootstrap cert, else input cert}
    SetCa -- none/failed --> NicEnd
    SetCa -- installed --> NewSession[CreateHttpSession]
    NewSession --> BJson2[BuildJson Bootstrap=FALSE]
    BJson2 --> RPhase[RunAsyncPhase 'recovery'\nRecoveryUrl]
    RPhase --> Capture[Capture recovery packet\nto disk - no DFCI changes]
    Capture --> NicEnd[Record NIC status]

    PhaseErr --> NicEnd
    NicEnd --> Done{Success OR\nServerReached?}
    Done -- Yes --> Restore
    Done -- No, more NICs --> Loop

    Restore[RestoreVariable\nCA cert + cipher list] --> Close[Close log / FreeConfig]
    Close --> End([Return status])
```
