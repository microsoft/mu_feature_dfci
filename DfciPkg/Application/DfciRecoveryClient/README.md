# DfciRecoveryClient

`DfciRecoveryClient.efi` is a capture-only UEFI Shell application for testing
the DFCI bootstrap and recovery HTTP contract. It does not locate a DFCI
protocol, read platform DFCI settings, use enrolled identities, write DFCI
variables, or apply returned packets.

Build it through `DfciPkg.dsc`, then copy the EFI image to a writable UEFI
filesystem. A typical invocation is:

```text
DfciRecoveryClient.efi \
  --bootstrap-url http://dfci-server/ztd/unauthenticated/dfci/recovery-bootstrap \
  --recovery-url https://dfci-server/ztd/unauthenticated/dfci/recovery-packets \
  --tenant-id 00000000-0000-0000-0000-000000000000 \
  --registration-id registration-id \
  --manufacturer "Microsoft Corporation" \
  --model "Surface Laptop Studio" \
  --serial-number serial-number \
  --owner-cert-thumbprint owner-sha1 \
  --https-thumbprint https-sha1 \
  --https-ca-cert fs0:\certs\https-ca.der \
  --tls-version TLSv1.2 \
  --tls-ciphers ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-SHA384:ECDHE-RSA-AES128-SHA256 \
  --output-dir fs0:\DfciRecoveryClient
```

## Configuration file

Pass `--config FILE` to load an ASCII or UTF-8 key/value file. Blank lines and
lines beginning with `#` are ignored. Values containing spaces may be enclosed
in double quotes; escape sequences and inline comments are not supported.

```text
DfciRecoveryClient.efi --config fs0:\recovery.cfg \
  --serial-number replacement-serial \
  --output-dir fs0:\RecoveryRun
```

Configuration is loaded first. Any option explicitly present on the command
line replaces the corresponding file value. See `DfciRecoveryClient.cfg.example`
for all supported keys. File paths such as `https_ca_cert=fs0:\certs\https-ca.der`
and `output_dir=fs0:\DfciRecoveryClient` are UEFI Shell paths.

`--recovery-url` can be omitted when the bootstrap `SettingsPacket` supplies
`Dfci.RecoveryUrl.String`. Recognized bootstrap values replace the command-line
recovery URL, bootstrap URL, tenant ID, registration ID, and HTTPS CA
certificate before a new recovery HTTP session is created.

Bootstrap `TransitionPacket1` and `TransitionPacket2` are decoded in order,
even when `SettingsPacket` is null or absent. Each must be a structurally valid
version-2 MSPA identity packet. Non-empty manufacturer, model, and serial-number
targets must exactly match the effective configuration; empty strings are DFCI
wildcards. A mismatch or malformed packet stops recovery.

For an owner-key update, the client parses the replacement DER certificate and
replaces the in-memory `owner_cert_thumbprint` with its uppercase SHA-1
thumbprint before building the recovery request's
`DdsWildcardCertificateThumbprint`. Other identities do not change the owner
thumbprint. An owner-unenrollment packet is rejected because it cannot provide
the owner thumbprint required by recovery. The configuration file and enrolled
DFCI identities are not modified.

If either transition changes the in-memory configuration, the client repeats the
complete bootstrap POST/poll exchange using the updated configuration and a fresh
HTTP session. This continues until a pass makes no transition-driven changes;
only then is recovery requested. Repeating the same owner certificate is a no-op
(thumbprint comparison ignores hex letter case). Settings from each response are
still applied, including a changed bootstrap URL or HTTPS CA for the next pass.
At most five bootstrap passes are allowed, including the initial exchange. If
the fifth pass still changes configuration, the client logs an error and returns
`EFI_ABORTED` without requesting recovery. Existing per-exchange retry and timeout
rules still apply, and any exchange or packet-processing error stops the run.

The output directory contains `events.jsonl`, request and response JSON, the raw
bootstrap settings packet and XML, a returned HTTPS certificate, and the final
recovery response. Transition packets are saved as
`bootstrap-TransitionPacket1.bin` / `bootstrap-TransitionPacket2.bin`, with
replacement owner certificates saved as the corresponding
`bootstrap-TransitionPacketN-owner-cert.der`. Each event record contains the tool
version, sequence number, event name, severity level, and escaped diagnostic message.
Each bootstrap exchange also has numbered `bootstrap-N-request.json` and
`bootstrap-N-response.json` captures. The unnumbered bootstrap artifacts represent
the latest exchange that supplied them.

## HTTP event tracing

Every HTTP transaction receives a monotonically increasing `request_id`. Use it
to correlate these lifecycle events in `events.jsonl`:

- `http.request.start` records the phase (`bootstrap` or `recovery`), operation
  (`submit` or `poll`), attempt, method, URL, header count, body size, and timeout.
- `http.request.complete` confirms that the request token completed successfully.
- `http.response.wait` marks the start of response processing.
- `http.response.headers` records the HTTP status, header count, and declared
  content length. `Location` and `Retry-After` are emitted as separate
  `http.response.header` events with the same `request_id`.
- `http.response.complete` confirms that the declared response body was read.
- `http.request.failed`, `http.response.failed`, and
  `http.response.body.failed` include a `stage` and EFI status to distinguish
  setup, submission, timeout, token completion, size-limit, and receive failures.

HTTP status fields (`http=` and response `status=`) use standard HTTP codes,
not UEFI enum values. For example, a rejected bootstrap POST reports
`bootstrap.post.failed efi=HTTP Error http=400` rather than `http=17`.
A value of `0` means no recognized HTTP status is available. This decoding is
for logging only; response handling and retry decisions still use the UEFI enum.

Request and response bodies are not copied into the event log because they can
contain device identifiers, certificates, and signed packets. POST request and
successful final response bodies are stored in the corresponding JSON artifacts.

## TLS diagnostics

The application accepts only `TLSv1.2`. The firmware HTTP stack does not expose
portable per-request TLS-version or negotiated-session getters, so the platform
must build `TlsDxe`/`HttpDxe` for TLS 1.2. Cipher input is validated and written
as RFC 5246 IANA IDs to `HttpTlsCipherList`; the previous variable is restored
on exit. The original `TlsCaCertificate` variable is always saved and restored
on exit. Immediately before the recovery HTTPS request, the client sets
`TlsCaCertificate` to a single DER CA certificate: the bootstrap-returned
`Dfci.HttpsCert.Binary` when present, otherwise the `--https-ca-cert` /
`https_ca_cert` file. If neither is available, recovery is not attempted and
the run fails with `EFI_NOT_FOUND`. The input certificate is also installed at
startup so an HTTPS bootstrap URL can use it.

The event log differentiates HTTP configuration, request, response, timeout,
certificate/hostname validation (`EFI_SECURITY_VIOLATION`), status-code, and
polling failures. Actual negotiated cipher and peer-certificate details are not
available through `EFI_HTTP_PROTOCOL`; use the configured cipher list plus the
TLS driver debug log when handshake-level telemetry is required.

Bootstrap packet validation is structural-only. The application bounds-checks
the MSSA payload and MSPA targets/certificate and exports them, but intentionally
does not authorize their signatures. Target matching and certificate parsing
are not proof of authenticity; use this diagnostic client only with trusted
bootstrap responses. Its build must provide a functional `BaseCryptLib` with
X.509 parsing and SHA-1 support (SHA-1 is used only for the protocol's certificate
identifier, not for signature authorization). The `DfciPkg.dsc` application
entry uses the OneCrypto-backed library and requires that protocol in firmware.
