// Apple SpeechAnalyzer behind a C ABI. See swift/include/pmcaption_speech.h
// for the contract; this file must not diverge from it.
//
// Measured on macOS 26.3 / M3 Max (see AGENTS.md): there is no practical
// concurrency cap — 48 analyzers ran in one process with no error, scaling
// linearly at ~0.022 RTF each — so one analyzer per channel in-process is the
// right shape, and the widely-cited "~3 recognizers" limit is about the legacy
// SFSpeechRecognizer, not this API.
//
// The analyzer's preferred input format is Int16 @ 16 kHz mono, NOT float32.
// AVAudioPCMBuffer.floatChannelData is nil on those buffers; assuming
// otherwise is a force-unwrap crash with no message.
import AVFoundation
import CoreMedia
import Foundation
import Speech

// MARK: - Registry

@available(macOS 26.0, *)
private final class Session: @unchecked Sendable {
    let handle: UInt64
    let cb: pmc_callback
    let user: UnsafeMutableRawPointer?
    let analyzer: SpeechAnalyzer
    let transcriber: SpeechTranscriber
    let cont: AsyncStream<AnalyzerInput>.Continuation
    let inFormat: AVAudioFormat
    let outFormat: AVAudioFormat
    let converter: AVAudioConverter

    let lock = NSLock()
    var framesPushed: Int64 = 0     // input frames, for flush() boundaries
    var outputFrames: Int64 = 0     // output frames, the analyzer's timeline
    var seq: UInt64 = 0
    var utt: UInt64 = 0
    var rev: UInt64 = 0
    var queued: Int32 = 0
    var dropped: UInt64 = 0
    var dead = false
    // A final result closes the utterance; the next partial opens a new one.
    var sawFinal = true

    init(handle: UInt64, cb: @escaping pmc_callback,
         user: UnsafeMutableRawPointer?, analyzer: SpeechAnalyzer,
         transcriber: SpeechTranscriber,
         cont: AsyncStream<AnalyzerInput>.Continuation,
         inFormat: AVAudioFormat, outFormat: AVAudioFormat,
         converter: AVAudioConverter) {
        self.handle = handle
        self.cb = cb
        self.user = user
        self.analyzer = analyzer
        self.transcriber = transcriber
        self.cont = cont
        self.inFormat = inFormat
        self.outFormat = outFormat
        self.converter = converter
    }

    // Called from the async result pump. Locking lives here, in a synchronous
    // method, because taking an NSLock directly inside an async function is an
    // error in the Swift 6 language mode.
    //
    // Utterance bookkeeping: a final closes the current utterance, so the next
    // result opens a new one. That is what lets a consumer treat a final as
    // superseding every partial that shares its (channel, utt).
    func beginResult(isFinal: Bool) -> (utt: UInt64, rev: UInt64) {
        lock.lock()
        defer { lock.unlock() }
        if sawFinal {
            utt += 1
            rev = 0
            sawFinal = false
        } else {
            rev += 1
        }
        if isFinal { sawFinal = true }
        return (utt, rev)
    }

    // Reserves `n` frames of the output timeline and returns where they start.
    // The analyzer requires strictly increasing, non-overlapping input times,
    // and the output timeline is the only one guaranteed contiguous.
    func takeOutputFrames(_ n: AVAudioFrameCount) -> Int64 {
        lock.lock()
        defer { lock.unlock() }
        let start = outputFrames
        outputFrames += Int64(n)
        return start
    }

    func markDead() {
        lock.lock()
        dead = true
        lock.unlock()
    }

    // Strings are borrowed by the callback, so build and pass in one scope.
    func emit(kind: UInt32, text: String, utt: UInt64, rev: UInt64,
              start: Double, end: Double, confidence: Double) {
        lock.lock()
        if dead && kind != UInt32(PMC_EVT_ENDED) && kind != UInt32(PMC_EVT_ERROR) {
            lock.unlock()
            return
        }
        seq += 1
        let s = seq
        lock.unlock()

        var t = text
        t.withUTF8 { raw in
            let base = raw.baseAddress.map { UnsafeRawPointer($0) }
            var ev = pmc_event(kind: kind, session: handle, seq: s, utt: utt,
                               rev: rev, start_s: start, end_s: end,
                               confidence: confidence,
                               text_utf8: base?.assumingMemoryBound(to: CChar.self),
                               text_len: Int32(raw.count))
            withUnsafePointer(to: &ev) { cb($0, user) }
        }
    }
}

@available(macOS 26.0, *)
private final class Registry: @unchecked Sendable {
    static let shared = Registry()
    private let lock = NSLock()
    private var sessions: [UInt64: Session] = [:]
    private var next: UInt64 = 1
    private var lastError = ""
    private var reserved: [String: Int] = [:]

    func add(_ make: (UInt64) -> Session?) -> UInt64 {
        lock.lock()
        let h = next
        next += 1
        lock.unlock()
        guard let s = make(h) else { return 0 }
        lock.lock()
        sessions[h] = s
        lock.unlock()
        return h
    }

    func get(_ h: UInt64) -> Session? {
        lock.lock()
        defer { lock.unlock() }
        return sessions[h]
    }

    func remove(_ h: UInt64) -> Session? {
        lock.lock()
        defer { lock.unlock() }
        return sessions.removeValue(forKey: h)
    }

    func setError(_ s: String) {
        lock.lock()
        lastError = s
        lock.unlock()
    }

    func error() -> String {
        lock.lock()
        defer { lock.unlock() }
        return lastError
    }

    // Reservations are refcounted: N channels on one locale must cost one
    // reservation, and maximumReservedLocales is only 5.
    func retainLocale(_ id: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        let n = reserved[id, default: 0]
        reserved[id] = n + 1
        return n == 0
    }

    func releaseLocale(_ id: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard let n = reserved[id], n > 0 else { return false }
        if n == 1 {
            reserved.removeValue(forKey: id)
            return true
        }
        reserved[id] = n - 1
        return false
    }
}

private func copyOut(_ s: String, _ buf: UnsafeMutablePointer<CChar>?,
                     _ cap: Int32) {
    guard let buf = buf, cap > 0 else { return }
    var bytes = Array(s.utf8.prefix(Int(cap) - 1))
    bytes.append(0)
    bytes.withUnsafeBufferPointer { src in
        _ = memcpy(buf, src.baseAddress!, src.count)
    }
}

// Blocks the calling thread on an async operation. Only used by the setup
// entry points, never on the audio path.
private func blockingWait<T>(timeoutMs: Int32,
                             _ body: @escaping @Sendable () async -> T) -> T? {
    let sem = DispatchSemaphore(value: 0)
    let box = Box<T>()
    Task.detached(priority: .userInitiated) {
        box.value = await body()
        sem.signal()
    }
    let deadline: DispatchTime = timeoutMs > 0
        ? .now() + .milliseconds(Int(timeoutMs)) : .distantFuture
    return sem.wait(timeout: deadline) == .success ? box.value : nil
}

private final class Box<T>: @unchecked Sendable {
    var value: T?
}

// MARK: - Process-wide entry points

@available(macOS 26.0, *)
@_cdecl("pmc_available")
public func shim_pmc_available() -> Int32 {
    return SpeechTranscriber.isAvailable ? 1 : 0
}

@available(macOS 26.0, *)
@_cdecl("pmc_max_reserved_locales")
public func shim_pmc_max_reserved_locales() -> Int32 {
    return Int32(AssetInventory.maximumReservedLocales)
}

@available(macOS 26.0, *)
@_cdecl("pmc_installed_locales")
public func shim_pmc_installed_locales(_ buf: UnsafeMutablePointer<CChar>?,
                                  _ cap: Int32) {
    let list = blockingWait(timeoutMs: 5000) { () async -> String in
        let locales = await SpeechTranscriber.installedLocales
        return locales.map { $0.identifier(.bcp47) }.joined(separator: ",")
    } ?? ""
    copyOut(list, buf, cap)
}

@available(macOS 26.0, *)
@_cdecl("pmc_locale_acquire")
public func shim_pmc_locale_acquire(_ bcp47: UnsafePointer<CChar>?,
                               _ timeoutMs: Int32) -> Int32 {
    let id = bcp47.map { String(cString: $0) } ?? "en-US"
    let locale = Locale(identifier: id)
    let first = Registry.shared.retainLocale(id)

    let rc = blockingWait(timeoutMs: timeoutMs) { () async -> Int32 in
        let probe = SpeechTranscriber(locale: locale,
                                      preset: .progressiveTranscription)
        if probe.selectedLocales.isEmpty {
            let supported = await SpeechTranscriber.supportedLocales
            if !supported.contains(where: { $0.identifier(.bcp47) == id }) {
                Registry.shared.setError("locale \(id) is not supported")
                return -1
            }
        }
        if first {
            do {
                _ = try await AssetInventory.reserve(locale: locale)
            } catch {
                Registry.shared.setError(
                    "reserve(\(id)) failed: \(error.localizedDescription)")
                return -2
            }
        }
        let status = await AssetInventory.status(forModules: [probe])
        if status != .installed {
            do {
                if let req = try await AssetInventory.assetInstallationRequest(
                    supporting: [probe]) {
                    try await req.downloadAndInstall()
                }
            } catch {
                Registry.shared.setError(
                    "model install for \(id) failed: \(error.localizedDescription)")
                return -3
            }
        }
        return 0
    }
    if rc == nil {
        Registry.shared.setError("timed out preparing locale \(id)")
        return -4
    }
    return rc!
}

@available(macOS 26.0, *)
@_cdecl("pmc_locale_release")
public func shim_pmc_locale_release(_ bcp47: UnsafePointer<CChar>?) {
    let id = bcp47.map { String(cString: $0) } ?? "en-US"
    guard Registry.shared.releaseLocale(id) else { return }
    let locale = Locale(identifier: id)
    Task.detached { _ = await AssetInventory.release(reservedLocale: locale) }
}

@available(macOS 26.0, *)
@_cdecl("pmc_last_error")
public func shim_pmc_last_error(_ buf: UnsafeMutablePointer<CChar>?, _ cap: Int32) {
    copyOut(Registry.shared.error(), buf, cap)
}

// MARK: - Session entry points

@available(macOS 26.0, *)
@_cdecl("pmc_open")
public func shim_pmc_open(_ bcp47: UnsafePointer<CChar>?, _ pushRate: Double,
                     _ options: UInt32, _ queueFrames: Int32,
                     _ cb: pmc_callback?, _ user: UnsafeMutableRawPointer?)
    -> UInt64 {
    guard let cb = cb else { return 0 }
    let id = bcp47.map { String(cString: $0) } ?? "en-US"
    let locale = Locale(identifier: id)

    var reporting: Set<SpeechTranscriber.ReportingOption> = []
    if options & UInt32(PMC_OPT_VOLATILE) != 0 { reporting.insert(.volatileResults) }
    if options & UInt32(PMC_OPT_FAST) != 0 { reporting.insert(.fastResults) }
    var attrs: Set<SpeechTranscriber.ResultAttributeOption> = []
    if options & UInt32(PMC_OPT_CONFIDENCE) != 0 { attrs.insert(.transcriptionConfidence) }
    if options & UInt32(PMC_OPT_TIMERANGE) != 0 { attrs.insert(.audioTimeRange) }
    let retention: SpeechAnalyzer.Options.ModelRetention =
        (options & UInt32(PMC_OPT_RETAIN) != 0) ? .processLifetime : .whileInUse

    let handle = Registry.shared.add { h -> Session? in
        let transcriber = SpeechTranscriber(locale: locale,
                                            transcriptionOptions: [],
                                            reportingOptions: reporting,
                                            attributeOptions: attrs)
        guard let outFormat = blockingWait(timeoutMs: 15000, {
            await SpeechAnalyzer.bestAvailableAudioFormat(
                compatibleWith: [transcriber])
        }) ?? nil else {
            Registry.shared.setError("no compatible audio format for \(id)")
            return nil
        }
        guard let inFormat = AVAudioFormat(commonFormat: .pcmFormatFloat32,
                                           sampleRate: pushRate, channels: 1,
                                           interleaved: false),
              let converter = AVAudioConverter(from: inFormat, to: outFormat)
        else {
            Registry.shared.setError("cannot convert \(pushRate) Hz mono float32 "
                                     + "to the analyzer format")
            return nil
        }

        var contRef: AsyncStream<AnalyzerInput>.Continuation!
        let cap = queueFrames > 0 ? Int(queueFrames) : 64
        let stream = AsyncStream<AnalyzerInput>(bufferingPolicy:
            .bufferingNewest(cap)) { c in contRef = c }
        let analyzer = SpeechAnalyzer(
            modules: [transcriber],
            options: .init(priority: .userInitiated, modelRetention: retention))

        let session = Session(handle: h, cb: cb, user: user, analyzer: analyzer,
                              transcriber: transcriber, cont: contRef,
                              inFormat: inFormat, outFormat: outFormat,
                              converter: converter)

        let started = blockingWait(timeoutMs: 15000, { () async -> String? in
            do {
                try await analyzer.prepareToAnalyze(in: outFormat)
                try await analyzer.start(inputSequence: stream)
                return nil
            } catch {
                return error.localizedDescription
            }
        })
        if started == nil {
            Registry.shared.setError("analyzer start timed out")
            return nil
        }
        if let err = started! {
            Registry.shared.setError("analyzer start failed: \(err)")
            return nil
        }

        // Result pump. Runs for the life of the session.
        //
        // Captures the session STRONGLY on purpose. This task is created inside
        // the registry's make() closure, i.e. before the session is stored, so
        // a weak capture can find nil if the task happens to start first — and
        // that channel then silently produces no results at all for the whole
        // session, while still accepting audio. Observed exactly once, on one
        // channel out of eight. The pump exits when the stream finishes, so the
        // strong reference does not leak.
        Task.detached(priority: .userInitiated) {
            do {
                for try await r in transcriber.results {
                    let text = String(r.text.characters)
                    let isFinal = r.isFinal
                    let (utt, rev) = session.beginResult(isFinal: isFinal)

                    // Confidence arrives as per-run attributes rather than one
                    // scalar; report the minimum, which is the honest summary
                    // for a caption operator deciding whether to trust a line.
                    // Minimum across runs, so the number means "the weakest
                    // word in this line" — but only over runs that contain
                    // actual words. A run holding just a comma carries
                    // confidence 0 and would otherwise drag an entire correct
                    // sentence down to 0.00, which then renders as a warning.
                    var conf = -1.0
                    if !attrs.isEmpty {
                        var lo = Double.greatestFiniteMagnitude
                        for run in r.text.runs {
                            guard let c = run.transcriptionConfidence else { continue }
                            let slice = r.text[run.range]
                            if String(slice.characters).contains(where: {
                                $0.isLetter || $0.isNumber
                            }) {
                                lo = min(lo, c)
                            }
                        }
                        if lo != .greatestFiniteMagnitude { conf = lo }
                    }

                    session.emit(kind: UInt32(isFinal ? PMC_EVT_FINAL
                                                      : PMC_EVT_PARTIAL),
                                 text: text, utt: utt, rev: rev,
                                 start: r.range.start.seconds,
                                 end: r.range.end.seconds, confidence: conf)
                }
                session.emit(kind: UInt32(PMC_EVT_ENDED), text: "", utt: 0,
                             rev: 0, start: 0, end: 0, confidence: -1)
            } catch {
                session.markDead()
                session.emit(kind: UInt32(PMC_EVT_ERROR),
                             text: error.localizedDescription, utt: 0, rev: 0,
                             start: 0, end: 0, confidence: -1)
            }
        }
        return session
    }

    if handle != 0, let s = Registry.shared.get(handle) {
        s.emit(kind: UInt32(PMC_EVT_READY), text: "", utt: 0, rev: 0, start: 0,
               end: 0, confidence: -1)
    }
    return handle
}

@available(macOS 26.0, *)
@_cdecl("pmc_push")
public func shim_pmc_push(_ h: UInt64, _ frames: UnsafePointer<Float>?,
                     _ n: Int32) -> Int32 {
    guard let s = Registry.shared.get(h), let frames = frames, n > 0 else {
        return -1
    }
    s.lock.lock()
    if s.dead {
        s.lock.unlock()
        return -1
    }
    let startFrame = s.framesPushed
    s.framesPushed += Int64(n)
    s.lock.unlock()

    guard let inBuf = AVAudioPCMBuffer(pcmFormat: s.inFormat,
                                       frameCapacity: AVAudioFrameCount(n)),
          let dst = inBuf.floatChannelData else { return -1 }
    inBuf.frameLength = AVAudioFrameCount(n)
    memcpy(dst[0], frames, Int(n) * MemoryLayout<Float>.size)

    // AVAudioConverter BUFFERS INTERNALLY and caps a single conversion at about
    // 4096 frames — feeding it 4800 returns 4096 and carries the rest into the
    // next call. So the number of output frames does not match the number of
    // input frames handed in, and timestamping from an input-frame counter
    // labels the next buffer with a time it has already covered. The analyzer
    // rejects that with "Audio input timestamp overlaps or precedes prior audio
    // input" and kills the channel.
    //
    // Two consequences, both load-bearing:
    //   * drain the converter in a loop until it runs dry, or audio is silently
    //     left inside it;
    //   * timestamp from an OUTPUT-frame counter in the OUTPUT timeline, which
    //     is contiguous by construction.
    var accepted = false
    var produced: AVAudioFrameCount = 0
    var dropped = false
    while true {
        guard let outBuf = AVAudioPCMBuffer(pcmFormat: s.outFormat,
                                            frameCapacity: 4096) else { break }
        var err: NSError?
        let status = s.converter.convert(to: outBuf, error: &err) { _, st in
            if accepted {
                st.pointee = .noDataNow
                return nil
            }
            accepted = true
            st.pointee = .haveData
            return inBuf
        }
        if err != nil { break }
        if outBuf.frameLength == 0 {
            if status == .haveData { continue }
            break
        }

        let startOut = s.takeOutputFrames(outBuf.frameLength)
        let ts = CMTime(value: startOut,
                        timescale: CMTimeScale(s.outFormat.sampleRate))
        if ProcessInfo.processInfo.environment["PMC_DEBUG"] != nil {
            FileHandle.standardError.write(
                "push h=\(h) in=\(n) out=\(outBuf.frameLength) tsFrame=\(startOut)\n"
                    .data(using: .utf8)!)
        }
        let result = s.cont.yield(AnalyzerInput(buffer: outBuf, bufferStartTime: ts))
        if case .enqueued = result {
            produced += outBuf.frameLength
        } else {
            dropped = true
        }
        if status != .haveData { break }
    }

    if dropped {
        s.lock.lock()
        s.dropped += UInt64(n)
        s.lock.unlock()
        return 0
    }
    return produced > 0 ? n : 0
}

@available(macOS 26.0, *)
@_cdecl("pmc_flush")
public func shim_pmc_flush(_ h: UInt64) -> Int32 {
    guard let s = Registry.shared.get(h) else { return -1 }
    let analyzer = s.analyzer
    s.lock.lock()
    let outNow = s.outputFrames
    s.lock.unlock()
    let t = CMTime(value: outNow, timescale: CMTimeScale(s.outFormat.sampleRate))
    Task.detached { try? await analyzer.finalize(through: t) }
    return 0
}

@available(macOS 26.0, *)
@_cdecl("pmc_close")
public func shim_pmc_close(_ h: UInt64) {
    guard let s = Registry.shared.remove(h) else { return }
    s.cont.finish()
    let analyzer = s.analyzer
    Task.detached { try? await analyzer.finalizeAndFinishThroughEndOfInput() }
}

@available(macOS 26.0, *)
@_cdecl("pmc_cancel")
public func shim_pmc_cancel(_ h: UInt64) {
    guard let s = Registry.shared.remove(h) else { return }
    s.lock.lock()
    s.dead = true
    s.lock.unlock()
    s.cont.finish()
    let analyzer = s.analyzer
    Task.detached { await analyzer.cancelAndFinishNow() }
}

@available(macOS 26.0, *)
@_cdecl("pmc_queued_frames")
public func shim_pmc_queued_frames(_ h: UInt64) -> Int32 {
    guard let s = Registry.shared.get(h) else { return 0 }
    s.lock.lock()
    defer { s.lock.unlock() }
    return s.queued
}

@available(macOS 26.0, *)
@_cdecl("pmc_dropped_frames")
public func shim_pmc_dropped_frames(_ h: UInt64) -> UInt64 {
    guard let s = Registry.shared.get(h) else { return 0 }
    s.lock.lock()
    defer { s.lock.unlock() }
    return s.dropped
}
