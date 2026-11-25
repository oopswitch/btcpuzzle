# btcpuzzle — lanhub pool client

Modified version of [VanitySearch](https://github.com/JeanLucPons/VanitySearch) by
Jean-Luc PONS. The scanning core (GPU/CPU key search, endomorphism, address
matching, keyspace handling) is unchanged. Only the pool communication layer was
replaced: the client no longer talks to `api.btcpuzzle.info`, it speaks the
**lanhub** protocol described in [`refs/docs/remote-api.md`](refs/docs/remote-api.md)
and implements lanhub's **pow mode** (`POST /api/pow`, six proof hash160s per
window).

Pool client mode originally created by ilkerccom for btcpuzzle.info.

## What the client does

```
POST /api/auth                  register the client npub, learn the hub pubkey
GET  /api/status                target address, puzzle number, solved / pow state
POST /api/chunks/claim          claim one window [current_hex, end_hex)
                                (auth track: "pow": true when [remote] pow=true)
       ... scan the window with the VanitySearch core ...
POST /api/chunks/{id}/heartbeat keep the lease alive (30s default); every
                                heartbeat reports the live `keys`/`rate`
                                telemetry, a pow window also sends
                                `proofs_done` after each proof
POST /api/pow                   submit SHA256(ascending 32B proof keys)
POST /api/win                   report a real target hit (with its private key)
POST /api/chunks/{id}/release   give the window back if it cannot be finished
```

* Endpoints, the hub URL, capability, heartbeat interval and the client/hub
  Nostr keys are read from a TOML config file — nothing is compiled in.
* Once auth succeeds every business `POST` is sealed with lanhub's **v2 static
  ECDH envelope** (AES-256-GCM). `GET /api/status` stays plaintext, as documented.
* The six pow proof `hash160`s are fed to the existing address engine as
  synthetic P2PKH addresses. The engine already compares hash160 values, so the
  scanning core is reused without changes. On success the client sorts the six
  private keys as 32-byte big-endian values, concatenates them and sends
  `SHA256(concat)` — exactly what `POST /api/pow` verifies.
* Pow is a **per-claim client choice** (2026-11 hub API): the auth track sends
  `"pow": true` when `[remote] pow=true` (default) and the hub attaches a task;
  `pow_enabled` in `/api/status` is only the hub's emergency availability gate,
  not a global mode switch. Anonymous claims never request pow.
* If the client opted out (`[remote] pow=false`), is on the anonymous track, a
  claimed window has no `task` (hub emergency gate / too-narrow window), or the
  hub's `pow_enabled` is false, the client falls back to
  `POST /api/chunks/{id}/done`.
* While scanning a pow window, each newly found proof triggers an immediate
  `heartbeat` with `proofs_done=k` (no position fields). That is UI telemetry
  only — the hub shows it as `chunks[].pow.done` in `/api/status`; it grants no
  credit and does not advance the frozen window.

## Build

### Windows (Visual Studio)

Open `VanitySearch.sln` (or `VanitySearch.vcxproj`) and build `Release|x64`.
The project needs CUDA + the MSVC toolset. It was verified with CUDA 13.3 and
the VS 2026 build tools (`v145`); the project uses `$(DefaultPlatformToolset)`,
so the toolset follows your installation.

The CUDA MSBuild integration is imported from
`$(CUDA_PATH)\extras\visual_studio_integration\MSBuildExtensions\CUDA 13.3.props`.
For a different toolkit, override the version, e.g.:

```powershell
msbuild VanitySearch.vcxproj /p:Configuration=Release /p:Platform=x64 /p:CudaMSBuildVersion=12.6
```

Adjust the `<CodeGeneration>` list in the project if your CUDA version does not
know `sm_120` (remove it; CUDA 12.8+ is recommended for RTX 50-series cards).

There are **no third-party runtime libraries**: HTTP uses WinHTTP and crypto
uses the repo's secp256k1 code plus Windows BCrypt, so no curl/OpenSSL/vcpkg
install is required on Windows.

### Linux / Docker

`make gpu=1 all` still works; on POSIX the transport uses libcurl and the crypto
uses OpenSSL (both are already linked by the Makefile):

```sh
sudo apt install build-essential g++-9 libcurl4-openssl-dev libssl-dev
make gpu=1 all
```

A Docker image is included:

```sh
docker build -t btcpuzzle-lanhub .
docker run --gpus all \
  -e LANHUB_URI=http://192.168.18.69:42069 \
  -e LANHUB_NSEC="nsec1..." \
  -e LANHUB_HUB_NPUB="npub1..." \
  btcpuzzle-lanhub
```

The container writes `/app/config.toml` from those environment variables (the
file is mode 600) and starts one client per visible GPU. You can also mount a
prepared `config.toml`/`identity.json` instead.

## Configure

Copy [`config.example.toml`](config.example.toml) to `config.toml` next to the
binary (or pass `-config`). Minimally:

```toml
[remote]
uri = "http://192.168.18.69:42069"

[identity]
nsec = "nsec1..."          # client private key (or secret_key = "64-hex")
hub_npub = "npub1..."      # hub public key pin (or hub_pubkey = "64-hex")
```

`identity_file = "identity.json"` is also supported (same schema as the Python
worker / luckfind); if the file is present it enables the auth track, matching
lanhub's "identity.json present ⇒ auth" convention. Inline `[identity]` keys win
over the file.

### Main keys

| Key | Default | Meaning |
|---|---|---|
| `[remote] uri` | required | hub base URL |
| `[remote] worker_name` | `vanity-<hostname>` | dashboard display name |
| `[remote] capability` | `2^40` (1099511627776) | keys per claim; hub splits windows to this width, capped at 2^41. When absent, a top-level `gpu_rotate_keys` (luckfind's rotation budget) is used instead |
| `[remote] pow` | `true` | opt into per-claim pow (`"pow": true`) on the auth track; set false for plain done |
| `[remote] heartbeat_seconds` | `30` | lease refresh interval |
| `[remote] gpu_index` | `0` | GPU index (same as `-gpuId`) |
| `[identity] nsec` / `secret_key` | — | client private key (`nsec1…` or 64-hex) |
| `[identity] npub` / `pubkey` | derived | optional consistency check |
| `[identity] hub_npub` / `hub_pubkey` | TOFU | hub public key pin |
| `[identity] hub_npub_sha256` | — | optional sha256(npub) pin |
| `[identity] identity_file` | `identity.json` | fallback identity file |
| `[btc] check_compressed_pk` | `true` | keep true: pow proofs are compressed-pubkey hash160s |
| `[btc] check_uncompressed_pk` | `false` | also compare uncompressed hashes |

Every endpoint path can be overridden under `[remote]`
(`status_path`, `auth_path`, `claim_path`, `heartbeat_path`, `done_path`,
`pow_path`, `win_path`, `release_path`, `health_path`). Path templates accept
`{id}` for the chunk id.

## Run

```sh
# config.toml is discovered in the current directory or next to the binary
./VanitySearch.exe

# explicit config / GPU / display name
./VanitySearch.exe -config config.toml -gpuId 0 -worker pc-1

# overrides
./VanitySearch.exe -capability 274877906944 -puzzle 71
```

Other flags: `-l` lists CUDA devices, `-g` sets the CUDA grid size. The
btcpuzzle.info flags (`-token`, `-pubkey`, `-apishare`, telegram, `-savekey`,
`-customrange`) no longer exist; notifications and the btcpuzzle.info account
integration were tied to that service.

## Behaviour notes

* **Window = one scan.** A claim is scanned from `current_hex` to `end_hex`
  (exclusive) and then reported with `POST /api/pow` (or `done`). A pow window
  is all-or-nothing: if any proof key is missing the client releases the window
  instead of claiming partial credit. `release` cancels the task and the hub
  hands the window to the next worker.
* **Target hits** are reported immediately from the key-found callback with
  `POST /api/win` (private key included on the auth track), and the key is also
  written locally to `WINNER_<address-prefix>.txt`. If the lease was reclaimed
  in the meantime, the client retries through lanhub's external-win path
  (`private_key` without `chunk_id`), so the key still reaches the hub.
* **Target representation:** a P2PKH or P2WPKH target is reduced to its hash160
  and re-encoded as P2PKH, because the pow proof targets are P2PKH-shaped
  hash160s and the scanning core compares hash160 values. P2SH/taproot targets
  cannot be expressed this way; when pow is opted in and available the client
  refuses to start rather than loop on windows it can never prove.
* **Global termination / solved broadcasts** are honoured from `claim`,
  `heartbeat`, `pow`, `win` and `/api/status`; the client stops cleanly.
* **Heartbeats:** non-pow chunks send only `worker_id` plus telemetry (the core
  does not expose a reliable live position). A pow chunk sends `proofs_done` on
  the periodic heartbeat and immediately on each new proof; the hub freezes the
  window, so there is nothing to park.
* **Telemetry:** every heartbeat carries `keys` (keys scanned by this process:
  finished windows plus the live window's progress) and `rate` (the same
  smoothed keys/s the terminal prints). `PoolClient::setProgressProvider()`
  wires it; `main.cpp` reads `VanitySearch::getScannedKeys()/getScanRate()` and
  folds a finished window's count into the cumulative total. This is what the
  hub's worker card shows — without it the hub can only average credited
  windows, which reads lower than the GPU's actual scanning rate.
* **Ctrl+C / SIGINT** stops the GPU scan, stops the heartbeat and then
  `POST`s `release` for the chunk in flight, so the hub gets the window back
  immediately (and cancels its pow task) instead of waiting for the lease TTL.
  The client exits with code 130 once the release round-trip finished; a second
  Ctrl+C quits immediately without waiting. On Windows the same handler covers
  Ctrl+Break, so a supervisor can stop a client without killing it.
* `poolclient.log` in the working directory contains the protocol log, including
  the `chunk <id> released (...)` line written by the shutdown path.

## Tests

The repo includes a self-contained mock hub that mirrors the reference
implementation byte for byte. The tests need `coincurve` and `cryptography`
(the same primitives the Python worker uses):

```sh
pip install coincurve cryptography
```

```powershell
python tests\gen_vectors.py                          # crypto vectors
powershell -ExecutionPolicy Bypass -File tests\build_test.ps1
build\test_lanhub.exe tests\vectors.json             # crypto/json/config checks
python tests\gen_vectors.py --check build\v2_from_cpp.json

powershell -ExecutionPolicy Bypass -File tests\build_protocol_test.ps1
python tests\run_mock_test.py                        # auth/claim/heartbeat/pow/win

# full GPU scan + pow against the mock (2^32-key window, ~1s on a 5070 Ti)
python tests\run_mock_test.py --exe x64\Release\VanitySearch.exe --window 0x100000000

# non-power-of-two window: guards the GPU range-split tail (the y-1 sentinel)
python tests\run_mock_test.py --exe x64\Release\VanitySearch.exe --window 20972655838

# full GPU scan + real target hit + POST /api/win (known test key in the window)
python tests\run_mock_test.py --exe x64\Release\VanitySearch.exe --window 0x100000000 --known-target

# interrupted client must release its chunk (drives the real Ctrl+C handler)
python tests\run_interrupt_test.py --exe x64\Release\VanitySearch.exe
```

The mock verifies the submitted digest, the v2 envelopes and the endpoint flow.
It also asserts that the client opted into pow (`"pow": true` on claim) and sent
the per-proof `proofs_done` heartbeats. The crypto vectors are generated from the
same `coincurve`/`cryptography` primitives the Python worker uses, and the
C++-produced envelope is decrypted by the Python reference in `--check`.

## Security

The client private key (`nsec`) is read from the config/identity file and only
kept in memory. The hub public key pin makes auth reject a substituted hub; when
the pin is omitted the first auth is trusted (TOFU) and the client logs it.
Found keys are written locally before being reported.
