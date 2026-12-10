# ProdMesh Caption — LAN API

One port serves both a WebSocket stream and a small read-only HTTP surface.
Default **8518**.

```
ws://<host>:8518/api/stream      live transcript stream
http://<host>:8518/api/status    server + device info
http://<host>:8518/api/channels  speaker roster
http://<host>:8518/api/transcript?since_seq=&limit=
```

The API is **read-only**. Clients can subscribe to speakers but cannot rename
one, change a setting, or stop capture — a caption encoder must not be able to
disrupt a service. There is no auth and no TLS: this is built for a closed
production network. Pin **Listen on** to that network's address (Settings → API)
if the machine is also on a public one.

## Concepts

- **A channel is a speaker.** `ch` is the 0-based device channel index and is
  the stable identity. Names and colors are display metadata and may change
  mid-service; `ch` will not.
- **`seq`** is one global monotonic counter across all messages. It is what
  `replay` resumes from.
- **`utt`** identifies an utterance within a channel. **A `final` supersedes
  every `partial` with the same `(ch, utt)`.** A client that only wants stable
  text subscribes to `final` alone and never has to diff anything.
- **`rev`** rises monotonically within an utterance, so a coalesced or
  out-of-order partial can be discarded.
- **`session_id`** is regenerated when the app starts. A client that sees a new
  one must discard any stored `seq`.

## Connecting

On connect the server sends `welcome`, then `channels`. Defaults are all
channels and events `["partial","final","state"]`. `speech` is opt-in — it is
chatty and most consumers do not want it.

## Server → client

```jsonc
{"type":"welcome","proto":1,"app":"prodmesh-caption","version":"0.1.0",
 "session_id":"5a10d18a","capabilities":["subscribe","unsubscribe","replay",
 "get","ping","speech"],"server_time_ms":1786415674778}

{"type":"channels","device":"Dante Virtual Soundcard","backend":"apple",
 "sample_rate":48000,
 "channels":[{"id":2,"name":"Pastor","color":"#e0603a","locale":""}]}

{"type":"partial","ch":2,"utt":12,"rev":3,"text":"and so we come to the",
 "t0":4.5,"t1":6.25,"wall_ms":1786415674778,"seq":1433}

{"type":"final","ch":2,"utt":12,"rev":4,"text":"And so we come to the reading.",
 "t0":4.5,"t1":7.10,"wall_ms":1786415674778,"conf":0.87,"seq":1434}

{"type":"speech","ch":2,"speaking":true}
{"type":"state","ch":2,"state":"degraded","detail":"transcription is behind"}
{"type":"tick","clients":3}
{"type":"error","code":"unsupported","message":"unknown type 'foo'"}
```

Every message carries `server_time_ms` (UTC epoch ms), so a client can measure
clock offset.

- `t0`/`t1` are seconds on that channel's audio timeline since capture started;
  `wall_ms` is the UTC time corresponding to `t0`.
- `conf` is **omitted** when the engine does not report confidence — it is never
  sent as `-1`. Values below ~0.3 usually mean a gated-out or bleeding channel
  rather than a hard word.
- `state` is one of `idle`, `loading`, `running`, `degraded`, `failed`.
- **`tick` arrives every 5 s and is half the health check.** A crashed app looks
  exactly like a quiet room; a stale `tick` does not. Treat >12 s without one as
  a fault.

## Client → server

Every request may carry `"id"`, echoed back as `"ref"`.

```jsonc
{"type":"subscribe","channels":"all"}
{"type":"subscribe","channels":[2,6],"events":["final"],"id":1}
{"type":"unsubscribe","channels":[6]}
{"type":"replay","since_seq":1400,"id":2}
{"type":"get","what":"channels"}     // or "status"
{"type":"ping","id":9}
```

`replay` responds with `replay_begin` (carrying `count` and `truncated`), then
the buffered messages, then `replay_end`. **`truncated: true` means the history
you asked for has been evicted** — resync from the current state rather than
assuming you have everything.

Replay uses the current channel/event subscription filter. Its count is the
number of matching messages; truncation still describes the shared history.
On connection, the current per-channel engine states follow the roster.

Roster and heartbeat messages (`channels`, `tick`) are not channel-specific and
reach every subscriber regardless of channel or event filter, so a client narrowed to one
speaker still learns when the device changes.

## Trying it

```bash
tools/wsprobe.py ws://localhost:8518/api/stream --channels 2,6 --events final
```

`wsprobe.py` is dependency-free on purpose — on a show network you cannot count
on being able to install anything.
