# ProdMesh Caption — contributor / agent guide

A Qt 6 C++ live-captioning app for production/broadcast. It captures the
individual channels of one multi-channel audio device, gives each channel a
name and a color (one channel = one speaker), transcribes each channel locally
with on-device speech-to-text, shows a dense chat-style transcript, and serves a
WebSocket API so LAN clients can subscribe to per-speaker updates.

Sibling project: `../prodmesh-rta` (SPL meter / RTA). Conventions here follow it
deliberately — read its `AGENTS.md` too. Deviations are listed below and each
has a reason.

## Architecture (header-only, no .cpp except main)

| File | Contents |
|---|---|
| `src/ring.h` | `ChannelRing` — SPSC float ring per channel, pre-roll reads, level tracking |
| `src/resample.h` | `Decimator` — device rate → 16 kHz mono, polyphase FIR |
| `src/automix.h` | `Automixer` — cross-channel energy gate (open-mic bleed suppression) |
| `src/channels.h` | `ChannelConfig` / `ChannelSet` — index, name, color, locale, enabled; QSettings persistence keyed by device |
| `src/audio.h` | `AudioEngine` — PortAudio enumerate/open, deinterleave, feed rings |
| `src/stt.h` | `SttBackend` interface, `SttSegment`, backend factory |
| `src/stt_apple.h` | `AppleBackend` — Apple SpeechAnalyzer via the Swift shim (macOS) |
| `src/stt_sherpa.h` | `SherpaBackend` — sherpa-onnx (cross-platform) |
| `src/stt_null.h` | `NullBackend` — no-op; the selftest fixture |
| `src/transcript.h` | `TranscriptStore` — per-channel utterances, global `seq`, replay ring |
| `src/widgets.h` | `TranscriptView`, `ChannelRail`, `namespace theme` |
| `src/api.h` | `CaptionApi` — QWebSocketServer + small HTTP responder on one port |
| `src/dialogs.h` | Settings dialogs (device, channels, transcription, display, API) |
| `src/mainwindow.h` | `MainWindow` — menus, status bar, the 50 ms tick |
| `src/pipeline.h` | `CapturePipeline` — rings → resample → gate → backend |
| `src/main.cpp` | `MainWindow`, dialogs, settings, headless path, `--selftest` |
| `swift/SpeechShim.swift` | Apple Speech shim, `@_cdecl` C ABI, macOS only |
| `swift/include/pmcaption_speech.h` | Hand-written C header — the contract of record |

Data flow: PortAudio callback → deinterleave → per-channel `ChannelRing` →
`Automixer` gate → `SttBackend::push()` → results marshalled to the main thread
→ `TranscriptStore` → `TranscriptView` + `CaptionApi`.

**Threading rule:** everything downstream of a backend result callback is
main-thread-only, via `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`.
That is what lets `TranscriptStore` and `CaptionApi` hold no locks at all.
Never block the audio callback and never allocate on it.

## Build & test

- macOS: `./build.sh` (installs qt/cmake/ninja/portaudio via Homebrew if
  missing). Windows: `build.bat`.
- **Always run the selftest after touching ring/resample/automix/transcript**:
  `./build/ProdMeshCaption.app/Contents/MacOS/ProdMeshCaption --selftest`
  (must print `PASS`; CI runs it and it gates releases).
- Headless: `--headless [--api PORT] [--bind ADDR]`. Provision first with
  `--configure <deviceIndex> <channels>`; both read the same QSettings the GUI
  writes. Probe with `tools/wsprobe.py`, protocol in `docs/api.md`.
- Other CLI modes: `--devices`, `--meter <dev> <chans> [secs]`,
  `--transcribe <dev> <chans> [secs]`, `--render <png> [preset] [w] [h]`.

## Measured facts (verified on macOS 26.3 / M3 Max, 2026-08-10)

These were established by spikes; don't re-derive them from documentation,
much of which is wrong on these points.

- **Apple `SpeechAnalyzer` has no practical concurrency cap.** 48 analyzers
  started in one process with no error; scaling is linear at ~0.022 RTF per
  stream, so the ceiling is compute (~45 real-time streams). The widely-cited
  "~3 recognizers" limit is about the legacy `SFSpeechRecognizer`, not this API.
  8 realtime channels cost ~⅓ of one core, and that cost lands in
  `Speech.framework/XPCServices/localspeechrecognition.xpc`, not in our process
  (we stay ~20 MB RSS). No model ships with the app on macOS.
- **AVAudioConverter buffers internally and caps a conversion at ~4096 frames.**
  Feeding it 4800 returns 4096 and carries the rest into the next call, so the
  output frame count does NOT match the input frame count you handed in.
  Timestamping `AnalyzerInput` from an input-frame counter therefore labels a
  buffer with a time already covered, and the analyzer kills the channel with
  "Audio input timestamp overlaps or precedes prior audio input". Drain the
  converter in a loop, and timestamp from an OUTPUT-frame counter in the output
  timeline — that one is contiguous by construction. This only shows up when a
  push exceeds 4096 frames, i.e. when the 300 ms pre-roll fires, which is why it
  reproduces with a quiet mic (gate starts closed) and not with a hot channel.
- **The analyzer's input format is Int16 @ 16 kHz mono**, not float32.
  `AVAudioPCMBuffer.floatChannelData` is nil on those buffers — convert with
  `AVAudioConverter` in the Swift shim. Getting this wrong is a force-unwrap
  crash (SIGTRAP) with no message.
- `AssetInventory.maximumReservedLocales` is **5**. 30 locales supported.
- **Command Line Tools alone are enough to build the Swift shim** — no full
  Xcode. CMake supports Swift on the **Ninja generator only**, and its Ninja
  path finds `swiftc` on PATH without calling `xcrun`.
- **PortAudio 19.7.0 works correctly on macOS 26**, including 16 discrete
  non-interleaved channels from a Pro Tools Audio Bridge. Discrete channel
  mapping verified 32/32 with zero crosstalk by tone loopback.
- **A speaker who never pauses never produces a final result.** The engine
  endpoints on silence, so a channel fed continuous speech emitted 105 partials
  and zero finals in 22 s while its neighbours finalised normally. The pipeline
  force-commits after `CapturePipeline::kMaxUtteranceMs`. Without that, the most
  talkative speaker in the room is the one whose captions never appear.
- **Flushing on the gate's closing EDGE chops every sentence.** A speaker dips
  below the threshold between words, so an edge-triggered flush finalises a
  fragment several times per sentence — producing one- and two-word lines and
  finals containing only punctuation. The closure has to persist
  (`kFlushAfterClosedMs`) before it counts as end-of-turn.
- **With one enabled channel the cross-channel gate is meaningless** — that
  channel is always the loudest, so it collapses into a bare noise gate at the
  floor and chatters. It stays open below two channels and lets the engine's own
  endpointing do the work.
- **Confidence must be the minimum over runs that contain WORDS.** A run holding
  just a comma carries confidence 0 and drags a whole correct sentence to 0.00,
  which then renders as a warning.
- **The cross-channel gate threshold must sit inside the bleed gap.** 9 dB gated
  out legitimate quieter speakers (one channel's mean confidence fell from 0.61
  to 0.21); real bleed sits 15-25 dB down, so the default is now 15 dB. NOTE
  this was tuned against a synthetic rig with no actual bleed in it — it can
  show the gate doing harm but cannot show it doing good. Retune against real
  room audio before trusting it.

## Gotchas (each of these has burned real time)

- **Binding a virtual audio device whose host app is not running HANGS the
  CoreAudio HAL** — it blocks in `mach_msg` inside `HALC_ProxyObject::HasProperty`
  and **poisons device binding for every other process** until the stuck process
  is killed. Seen with the L-ISA Audio Bridge (112 ch) with no L-ISA processor
  running. *Enumeration* is safe; *binding* is not. Always open on a worker
  thread with a watchdog and surface "device not responding". Never bind from
  the UI thread.
- **A device can open successfully and deliver zero frames** (NDI Audio with no
  active source). Treat "opened but silent" as its own state, distinct from
  "failed to open" — otherwise it looks like a working, silent show.
- **clangd/IDE diagnostics in this repo are false positives** (unresolved Qt /
  PortAudio include paths). The compiler via `build.sh` is the arbiter.
- **macOS bundles**: CMake writes `Info.plist` at *configure* time — any
  `rm -rf` of the .app must happen before `cmake -B`. Never `cmake --build`
  into an already-macdeployqt'd bundle (two Qt copies → startup crash). After
  macdeployqt, always re-sign or Apple Silicon SIGKILLs the app.
- **macOS mic permission**: launch via `open build/ProdMeshCaption.app`.
  Ad-hoc signatures change per rebuild and can re-trigger the prompt. Headless
  must still run the binary *inside* the signed bundle, or TCC attribution
  breaks and the app records silence.
- **Qt stylesheets**: do NOT add QSS box rules (background/border) to
  QComboBox/QSpinBox — any box rule suppresses Fusion's native arrow glyphs.
- **Linking the Swift archive makes CMake pick swiftc as the linker driver for
  the whole executable**, and swiftc rejects the `-Wl,-u,...` flag Qt passes for
  its permission plugins. `LINKER_LANGUAGE CXX` on the `caption` target forces
  the C++ driver back. Symptom: `error: unknown argument:
  '-Wl,-u,_QDarwinMicrophonePermissionRequest'`.
- **Swift functions exported with `@_cdecl` must not share a name with the C
  declaration** in the imported header, or the Swift side is an invalid
  redeclaration. Hence `shim_pmc_open` exporting the symbol `pmc_open`.
- **Taking an NSLock directly inside an `async` function is an error in the
  Swift 6 language mode.** Put the locking in a synchronous method and call
  that from the async context (see `Session.beginResult`).
- **A queued result callback outlives the backend.** `AppleBackend::trampoline`
  hops to the main thread with a raw `this`; changing device or channels while a
  channel is mid-utterance destroys the backend before that lambda runs. Guarded
  with a `shared_ptr<bool>` alive flag — same pattern as `AudioEngine`.
- `PMC_DEBUG=1` logs every push (input frames, output frames, timestamp frame)
  to stderr. That is how the timestamp bug above was found; reach for it first
  when a channel dies for no visible reason.

## Conventions

- C++17, Qt-idiomatic; 4-space indent, ~80-col lines, sparse comments that
  explain *why* (constraints, units, measured limits), not what.
- Header-only; classes defined inline in `.h` with `#pragma once`. Members
  `m_camelCase`, constants `kCamelCase`.
- New user-facing options go in **Settings menu dialogs**, not extra inline
  controls in the main window.
- Audio is float32 internally; STT is fed mono 16 kHz. Levels are dBFS.
- The API is read-only (GET + WS subscribe/push), CORS `*`, no auth, no TLS —
  closed show networks. It must stay side-effect-free: no renaming speakers or
  starting/stopping capture from the network.
- **Deviation from prodmesh-rta**: this project takes third-party dependencies
  (PortAudio, later sherpa-onnx). Qt Multimedia cannot address discrete
  channels — `QAudioFormat::ChannelConfig` is a positional bitmask over a 22.2
  *speaker layout* with no "discrete channel N" concept — and discrete
  multichannel is the entire premise of this app.
