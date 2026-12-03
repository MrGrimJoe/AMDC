# AMDT over HTTP

AMDT rides on HTTP's ordinary content-coding negotiation, so no new protocol is needed and clients that know nothing about
AMDT keep working.

| token | meaning |
|---|---|
| `amdt-z` | an AMDT stream that may use every codec of this implementation, including codec 16 (zstd + transforms) |
| `amdt` | an AMDT stream restricted to the built-in codecs (raw, LZ4-format, fill) |

These tokens are **private** (not in the IANA HTTP Content Coding registry); registering them would be the first step for any
public deployment.

## Exchange

```
GET /data/records.bin HTTP/1.1
Accept-Encoding: amdt-z, amdt            <- the client can decode both

HTTP/1.1 200 OK
Content-Encoding: amdt-z                 <- the server picked the strongest token it knows
Vary: Accept-Encoding
X-Original-Length: 4800000               <- informational (compressed length is not known up front)
Connection: close                        <- body is close-delimited, so it can be produced while it is sent
<AMDT stream>
```

Rules implemented by `tools/amdt_http.py`:

* A client that offers neither token gets the file unchanged (`identity`, with `Content-Length`). `q=0` is honoured.
* The server answers `identity` for `Range` requests, files under 1 KiB, and already-compressed types (zip, gz, jpg, mp4, ...).
* The server pipes the file through `amdct enc` (so bytes start flowing at once); the client pipes the body into `amdct dec`.
* `Vary: Accept-Encoding` is always sent so caches keep the variants apart.
* A damaged or truncated body can never produce wrong data: every block is verified and the stream has an end frame
  (`amdct dec` exits non-zero and the client deletes its partial output).

Run it: `python3 tools/amdt_http.py serve --root DIR --port 8080`, then
`python3 tools/amdt_http.py get http://127.0.0.1:8080/file OUT`. Test: `python3 tests/test_http.py build`.

## What this does and does not give you

* It works today for **application-to-server traffic**: Android/desktop apps, download managers, API clients, internal tools,
  anything where you control the client (use the Java/JNI package in `android/`, or the C API in `src/amdt_c.h`).
* **Unmodified browsers will not decode it**, because they do not know these tokens. A website would need a service
  worker / WASM decoder, or the IANA registration plus browser support, which is outside this project.
* TLS is orthogonal: AMDT is carried inside the HTTP body, so HTTPS works unchanged and intermediaries never see compressed
  data they would have to modify. Compressing data that mixes secrets with attacker-controlled content (the BREACH class of
  attack) is a deployment risk for any HTTP compression, not specific to AMDT.

## Raw TCP / TLS (design only, not implemented)

For non-HTTP transfers the existing 12-byte Hello is the negotiation. Over TLS the natural signal is an ALPN protocol id
(`amdt/1`, unregistered) so the server knows to expect the Hello straight after the handshake. `amdct serve/send` speak the Hello
over plain TCP today; TLS framing is left to the embedding application.
