// Plays one mono WAV per discrete OUTPUT channel of a CoreAudio device.
//
// Point it at a loopback device (a Pro Tools Audio Bridge, Dante Virtual
// Soundcard looped in Dante Controller, BlackHole) and the app can then capture
// those same channels as discrete inputs. That turns one Mac into a complete
// multi-speaker test rig — no console, no interface, no second machine.
//
//   soundcheck <coreAudioDeviceId> <dir> [nch] [--once]
//
// Device ids come from `ProdMeshCaption --devices`? No: those are PortAudio
// indices. Run with no arguments to list CoreAudio device ids.
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAXCH 64

static float *g_pcm[MAXCH];
static long g_len[MAXCH];
static long g_pos[MAXCH];
static int g_ch = 0;
static int g_loop = 1;
static volatile int g_done = 0;

static char *cfstr(CFStringRef s, char *buf, int n) {
    buf[0] = 0;
    if (s) CFStringGetCString(s, buf, n, kCFStringEncodingUTF8);
    return buf;
}

static void listDevices(void) {
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyDevices,
                                    kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size);
    AudioObjectID *ids = (AudioObjectID *)malloc(size);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids);
    const int n = size / sizeof(AudioObjectID);
    char buf[256];
    printf("%-8s %-44s %5s\n", "id", "name", "out");
    for (int i = 0; i < n; ++i) {
        AudioObjectPropertyAddress ca = {kAudioDevicePropertyStreamConfiguration,
                                         kAudioObjectPropertyScopeOutput, 0};
        UInt32 cs = 0;
        if (AudioObjectGetPropertyDataSize(ids[i], &ca, 0, NULL, &cs) != noErr || !cs)
            continue;
        AudioBufferList *bl = (AudioBufferList *)malloc(cs);
        UInt32 nc = 0;
        if (AudioObjectGetPropertyData(ids[i], &ca, 0, NULL, &cs, bl) == noErr)
            for (UInt32 b = 0; b < bl->mNumberBuffers; ++b)
                nc += bl->mBuffers[b].mNumberChannels;
        free(bl);
        if (!nc) continue;
        CFStringRef nm = NULL;
        UInt32 s2 = sizeof(nm);
        AudioObjectPropertyAddress na = {kAudioObjectPropertyName,
                                         kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain};
        AudioObjectGetPropertyData(ids[i], &na, 0, NULL, &s2, &nm);
        printf("%-8u %-44.44s %5u\n", ids[i], cfstr(nm, buf, sizeof(buf)), nc);
        if (nm) CFRelease(nm);
    }
    free(ids);
}

// Loads a WAV as mono float32 @ 48 kHz.
static int loadWav(const char *path, float **out, long *n) {
    CFStringRef p = CFStringCreateWithCString(NULL, path, kCFStringEncodingUTF8);
    CFURLRef u = CFURLCreateWithFileSystemPath(NULL, p, kCFURLPOSIXPathStyle, false);
    CFRelease(p);
    ExtAudioFileRef f = NULL;
    OSStatus st = ExtAudioFileOpenURL(u, &f);
    CFRelease(u);
    if (st != noErr) return 0;

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = 48000;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mBitsPerChannel = 32;
    fmt.mChannelsPerFrame = 1;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 4;
    fmt.mBytesPerPacket = 4;
    ExtAudioFileSetProperty(f, kExtAudioFileProperty_ClientDataFormat,
                            sizeof(fmt), &fmt);

    SInt64 frames = 0;
    UInt32 s = sizeof(frames);
    ExtAudioFileGetProperty(f, kExtAudioFileProperty_FileLengthFrames, &s, &frames);
    // Converted length can exceed the file's native frame count; leave slack.
    float *buf = (float *)calloc((size_t)frames * 2 + 48000, sizeof(float));
    long total = 0;
    for (;;) {
        UInt32 want = 4096;
        AudioBufferList abl;
        abl.mNumberBuffers = 1;
        abl.mBuffers[0].mNumberChannels = 1;
        abl.mBuffers[0].mDataByteSize = want * sizeof(float);
        abl.mBuffers[0].mData = buf + total;
        if (ExtAudioFileRead(f, &want, &abl) != noErr || want == 0) break;
        total += want;
    }
    ExtAudioFileDispose(f);
    *out = buf;
    *n = total;
    return total > 0;
}

static OSStatus renderCb(void *ref, AudioUnitRenderActionFlags *flags,
                         const AudioTimeStamp *ts, UInt32 bus, UInt32 n,
                         AudioBufferList *io) {
    (void)ref; (void)flags; (void)ts; (void)bus;
    int allDone = 1;
    for (UInt32 b = 0; b < io->mNumberBuffers; ++b) {
        float *out = (float *)io->mBuffers[b].mData;
        const int c = (int)b;
        if (c >= g_ch || !g_pcm[c]) { memset(out, 0, n * sizeof(float)); continue; }
        for (UInt32 i = 0; i < n; ++i) {
            if (g_pos[c] < g_len[c]) {
                out[i] = g_pcm[c][g_pos[c]++];
                allDone = 0;
            } else if (g_loop) {
                // Stagger the restart so channels do not all talk in lockstep,
                // which is both unrealistic and useless for testing a gate.
                g_pos[c] = 0;
                out[i] = 0.0f;
                allDone = 0;
            } else {
                out[i] = 0.0f;
            }
        }
    }
    if (allDone) g_done = 1;
    return noErr;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3) {
        printf("usage: soundcheck <deviceId> <dir> [nch] [--once]\n\n");
        listDevices();
        return 1;
    }
    const AudioObjectID dev = (AudioObjectID)atoi(argv[1]);
    const char *dir = argv[2];
    int want = (argc > 3 && argv[3][0] != '-') ? atoi(argv[3]) : 8;
    for (int i = 3; i < argc; ++i)
        if (!strcmp(argv[i], "--once")) g_loop = 0;
    if (want > MAXCH) want = MAXCH;

    for (int i = 0; i < want; ++i) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/ch%02d.wav", dir, i + 1);
        if (!loadWav(path, &g_pcm[i], &g_len[i])) {
            if (i == 0) { printf("no files found in %s\n", dir); return 1; }
            break;
        }
        // Offset each channel's start so talkers overlap the way a real room
        // does — this is what makes the automixer worth testing at all.
        g_pos[i] = -(long)(i * 24000);  // 0.5 s stagger
        if (g_pos[i] < 0) { g_pos[i] = 0; }
        printf("ch%-3d %.2f s  %s\n", i + 1, g_len[i] / 48000.0, path);
        g_ch = i + 1;
    }
    printf("\nplaying %d channels to device %u%s\n", g_ch, dev,
           g_loop ? " (looping, Ctrl-C to stop)" : "");

    AudioComponentDescription desc = {kAudioUnitType_Output,
                                      kAudioUnitSubType_HALOutput,
                                      kAudioUnitManufacturer_Apple, 0, 0};
    AudioUnit au = NULL;
    AudioComponentInstanceNew(AudioComponentFindNext(NULL, &desc), &au);
    UInt32 one = 1, zero = 0;
    AudioUnitSetProperty(au, kAudioOutputUnitProperty_EnableIO,
                         kAudioUnitScope_Output, 0, &one, sizeof(one));
    AudioUnitSetProperty(au, kAudioOutputUnitProperty_EnableIO,
                         kAudioUnitScope_Input, 1, &zero, sizeof(zero));
    OSStatus st = AudioUnitSetProperty(au, kAudioOutputUnitProperty_CurrentDevice,
                                       kAudioUnitScope_Global, 0, &dev, sizeof(dev));
    if (st != noErr) { printf("bind device failed: %d\n", (int)st); return 1; }

    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate = 48000;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked |
                     kAudioFormatFlagIsNonInterleaved;
    f.mBitsPerChannel = 32;
    f.mChannelsPerFrame = g_ch;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 4;
    f.mBytesPerPacket = 4;
    st = AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input, 0, &f, sizeof(f));
    if (st != noErr) { printf("set format failed: %d\n", (int)st); return 1; }

    AURenderCallbackStruct cb = {renderCb, NULL};
    AudioUnitSetProperty(au, kAudioUnitProperty_SetRenderCallback,
                         kAudioUnitScope_Input, 0, &cb, sizeof(cb));
    st = AudioUnitInitialize(au);
    if (st != noErr) { printf("initialize failed: %d\n", (int)st); return 1; }
    AudioOutputUnitStart(au);

    while (!g_done) usleep(100000);
    AudioOutputUnitStop(au);
    AudioUnitUninitialize(au);
    AudioComponentInstanceDispose(au);
    return 0;
}
