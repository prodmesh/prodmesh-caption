// C ABI over macOS 26's Speech framework (SpeechAnalyzer / SpeechTranscriber).
//
// Implemented by swift/SpeechShim.swift via @_cdecl. Hand-written on purpose:
// @_cdecl symbols never appear in -emit-objc-header output, so there is nothing
// to generate — this header IS the contract of record.
//
// Two rules that keep the boundary safe:
//   1. Sessions are integer handles into a Swift-side registry, never object
//      pointers. Use-after-close is then an error return, not a SIGSEGV in the
//      middle of a service.
//   2. Strings are BORROWED. `text_utf8` is valid only for the duration of the
//      callback. Nothing crosses this boundary that either side must free,
//      which removes the whole class of cross-language allocator bugs.
#ifndef PMCAPTION_SPEECH_H
#define PMCAPTION_SPEECH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t pmc_handle; /* 0 = invalid */

enum { /* pmc_event.kind */
    PMC_EVT_READY = 0,   /* analyzer started; audio may be pushed          */
    PMC_EVT_PARTIAL = 1, /* volatile hypothesis, will be superseded        */
    PMC_EVT_FINAL = 2,   /* stable; supersedes partials of the same utt    */
    PMC_EVT_ERROR = 3,   /* text = message; the session is dead            */
    PMC_EVT_ENDED = 4    /* last event for this session; handle is free    */
};

enum { /* pmc_open options bitmask */
    PMC_OPT_VOLATILE = 1u << 0,   /* .volatileResults (partial results)    */
    PMC_OPT_FAST = 1u << 1,       /* .fastResults                          */
    PMC_OPT_CONFIDENCE = 1u << 2, /* .transcriptionConfidence attribute    */
    PMC_OPT_TIMERANGE = 1u << 3,  /* .audioTimeRange attribute             */
    PMC_OPT_RETAIN = 1u << 4      /* ModelRetention .processLifetime       */
};

typedef struct {
    uint32_t kind;
    pmc_handle session;
    uint64_t seq;       /* monotonic per session, gapless                  */
    uint64_t utt;       /* utterance id; partials share their final's      */
    uint64_t rev;       /* monotonic within an utterance                   */
    double start_s;     /* session audio timeline, seconds                 */
    double end_s;
    double confidence;  /* -1.0 when unknown or not requested              */
    const char *text_utf8; /* BORROWED — valid only inside the callback    */
    int32_t text_len;      /* bytes, excluding NUL                         */
} pmc_event;

/* Invoked on an arbitrary Swift concurrency thread. Must not block and must
   not call back into pmc_*. Copy anything you need before returning. */
typedef void (*pmc_callback)(const pmc_event *ev, void *user);

/* ---- process-wide ------------------------------------------------------ */

/* SpeechTranscriber.isAvailable */
int32_t pmc_available(void);
/* AssetInventory.maximumReservedLocales */
int32_t pmc_max_reserved_locales(void);
/* Writes a comma-separated BCP-47 list of INSTALLED locales into buf. */
void pmc_installed_locales(char *buf, int32_t cap);
/* Reserve the locale and make sure its model is installed. Blocks up to
   timeout_ms. 0 = ready, -1 = unsupported, -2 = reservation cap reached,
   -3 = install failed, -4 = timed out (install continues in background). */
int32_t pmc_locale_acquire(const char *bcp47, int32_t timeout_ms);
void pmc_locale_release(const char *bcp47);
/* Copies the most recent error message into a caller-provided buffer. */
void pmc_last_error(char *buf, int32_t cap);

/* ---- per session ------------------------------------------------------- */

/* `push_sample_rate` is the rate of the mono float32 frames the caller will
   push; the shim converts to whatever the analyzer wants (Int16 @ 16 kHz on
   macOS 26). `queue_frames` bounds the input buffer — when it is full, push
   drops rather than blocking. Returns 0 on failure (see pmc_last_error). */
pmc_handle pmc_open(const char *bcp47, double push_sample_rate,
                    uint32_t options, int32_t queue_frames, pmc_callback cb,
                    void *user);
/* Mono float32 at push_sample_rate. Non-blocking. Returns frames accepted;
   0 = queue full (caller must DROP, never block); <0 = session dead. */
int32_t pmc_push(pmc_handle h, const float *frames, int32_t n);
/* Force an utterance boundary without tearing the session down. */
int32_t pmc_flush(pmc_handle h);
/* Graceful: drains, emits a final, then PMC_EVT_ENDED. */
void pmc_close(pmc_handle h);
/* Immediate: no further events for this handle. */
void pmc_cancel(pmc_handle h);
/* Frames pushed but not yet handed to the analyzer, and lifetime drops. */
int32_t pmc_queued_frames(pmc_handle h);
uint64_t pmc_dropped_frames(pmc_handle h);

#ifdef __cplusplus
}
#endif

#endif /* PMCAPTION_SPEECH_H */
