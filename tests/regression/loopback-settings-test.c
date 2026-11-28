/* Run the real loopback command against pretend Core Audio devices. Every
 * AudioObject/AudioDevice call is replaced; no installed driver is queried.
 * Synthetic capture advances when the command waits, without wall-clock sleep.
 */
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>

static OSStatus fake_size(AudioObjectID, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32*);
static OSStatus fake_get(AudioObjectID, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32*, void*);
static OSStatus fake_set(AudioObjectID, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32, const void*);
static OSStatus fake_create(AudioObjectID, AudioDeviceIOProc, void*, AudioDeviceIOProcID*);
static OSStatus fake_start(AudioObjectID, AudioDeviceIOProcID);
static OSStatus fake_stop(AudioObjectID, AudioDeviceIOProcID);
static OSStatus fake_destroy(AudioObjectID, AudioDeviceIOProcID);
static int fake_sleep(useconds_t);

#define AudioObjectGetPropertyDataSize fake_size
#define AudioObjectGetPropertyData fake_get
#define AudioObjectSetPropertyData fake_set
#define AudioDeviceCreateIOProcID fake_create
#define AudioDeviceStart fake_start
#define AudioDeviceStop fake_stop
#define AudioDeviceDestroyIOProcID fake_destroy
#define usleep fake_sleep
#define main loopback_main
#include "../../tools/hal-loopback/main.c"
#undef main

enum { PLAY = 11, CAPTURE = 12 };
typedef struct {
    double rate, original_rate, pending_rate;
    unsigned buffer, original_buffer, rate_writes, buffer_writes;
    bool fail_rate, fail_buffer, ignore_rate, ignore_buffer;
    bool fail_restore_rate, fail_restore_buffer, ignore_restore_buffer;
    bool fail_snapshot, rate_changes_buffer;
} FakeDevice;
static FakeDevice devices[2];
static unsigned checks, failures, writes, queries, creates, starts, stops, destroys;
static unsigned fail_create, fail_start, active, sync_errors, restore_while_active;
static bool no_rates;
static Loop* streaming;

static void check(bool ok, const char* claim)
{
    checks++;
    if (!ok) { failures++; fprintf(stderr, "FAIL: %s\n", claim); }
}

static FakeDevice* device(AudioObjectID id)
{
    return id == PLAY ? &devices[0] : id == CAPTURE ? &devices[1] : NULL;
}

static OSStatus fake_size(AudioObjectID id, const AudioObjectPropertyAddress* a,
                           UInt32 qsize, const void* qualifier, UInt32* bytes)
{
    (void)qsize; (void)qualifier;
    queries++;
    if (id == kAudioObjectSystemObject && a->mSelector == kAudioHardwarePropertyDevices)
        *bytes = 2 * sizeof(AudioObjectID);
    else if (device(id) && a->mSelector == kAudioDevicePropertyStreams)
        *bytes = sizeof(AudioObjectID);
    else if (device(id) && a->mSelector == kAudioDevicePropertyAvailableNominalSampleRates && !no_rates)
        *bytes = 2 * sizeof(AudioValueRange);
    else return kAudioHardwareUnknownPropertyError;
    return noErr;
}

static OSStatus fake_get(AudioObjectID id, const AudioObjectPropertyAddress* a,
                          UInt32 qsize, const void* qualifier, UInt32* bytes, void* out)
{
    (void)qsize; (void)qualifier;
    queries++;
    if (id == kAudioObjectSystemObject && a->mSelector == kAudioHardwarePropertyDevices) {
        AudioObjectID ids[] = {PLAY, CAPTURE};
        memcpy(out, ids, sizeof ids); *bytes = sizeof ids;
        return noErr;
    }
    if ((id == PLAY + 100 || id == CAPTURE + 100) && a->mSelector == kAudioStreamPropertyVirtualFormat) {
        AudioStreamBasicDescription format = {.mChannelsPerFrame = 4};
        memcpy(out, &format, sizeof format); *bytes = sizeof format;
        return noErr;
    }
    FakeDevice* d = device(id);
    if (!d) return kAudioHardwareBadObjectError;
    switch (a->mSelector) {
        case kAudioDevicePropertyDeviceUID:
        case kAudioObjectPropertyName: {
            const char* name = id == PLAY ? "net.batarelo.EMUTrackerPre.3F19-FAKE" : "External";
            *(CFStringRef*)out = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
            *bytes = sizeof(CFStringRef);
            return noErr;
        }
        case kAudioDevicePropertyNominalSampleRate:
            if (d->fail_snapshot) return kAudioHardwareUnspecifiedError;
            *(Float64*)out = d->rate; *bytes = sizeof(Float64); return noErr;
        case kAudioDevicePropertyBufferFrameSize:
            *(UInt32*)out = d->buffer; *bytes = sizeof(UInt32); return noErr;
        case kAudioDevicePropertyStreams:
            *(AudioObjectID*)out = id + 100; *bytes = sizeof(AudioObjectID); return noErr;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange ranges[] = {{48000, 48000}, {96000, 96000}};
            memcpy(out, ranges, sizeof ranges); *bytes = sizeof ranges; return noErr;
        }
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
            *(UInt32*)out = 0; *bytes = sizeof(UInt32); return noErr;
        default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus fake_set(AudioObjectID id, const AudioObjectPropertyAddress* a,
                          UInt32 qsize, const void* qualifier, UInt32 bytes, const void* in)
{
    (void)qsize; (void)qualifier; (void)bytes;
    FakeDevice* d = device(id);
    if (!d) return kAudioHardwareBadObjectError;
    if (a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        double want = *(const Float64*)in;
        writes++; d->rate_writes++;
        bool restore = want == d->original_rate;
        if (restore && active) restore_while_active++;
        if ((restore && d->fail_restore_rate) || (!restore && d->fail_rate))
            return kAudioHardwareUnspecifiedError;
        if (!restore && d->ignore_rate) {
            /* SET accepted but not yet applied: GET continues to show the
             * original rate. Cleanup must still issue a cancelling SET. */
            d->pending_rate = want;
            return noErr;
        }
        d->rate = want; d->pending_rate = 0;
        if (d->rate_changes_buffer) d->buffer = 64;
        return noErr;
    }
    if (a->mSelector == kAudioDevicePropertyBufferFrameSize) {
        unsigned want = *(const UInt32*)in;
        writes++; d->buffer_writes++;
        bool restore = want == d->original_buffer;
        if (restore && active) restore_while_active++;
        if ((restore && d->fail_restore_buffer) || (!restore && d->fail_buffer))
            return kAudioHardwareUnspecifiedError;
        if ((!restore && d->ignore_buffer) || (restore && d->ignore_restore_buffer)) return noErr;
        d->buffer = want;
        return noErr;
    }
    if (a->mSelector == 'emuR') return noErr; /* diagnostic reset, no configuration */
    check(false, "the command only writes rate/buffer and diagnostic reset");
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus fake_create(AudioObjectID id, AudioDeviceIOProc proc, void* context, AudioDeviceIOProcID* out)
{
    (void)id; (void)proc;
    creates++;
    if (creates == fail_create) return kAudioHardwareUnspecifiedError;
    streaming = context;
    *out = (AudioDeviceIOProcID)(uintptr_t)creates;
    return noErr;
}

static OSStatus fake_start(AudioObjectID id, AudioDeviceIOProcID proc)
{
    (void)id; (void)proc;
    starts++;
    if (starts == fail_start) return kAudioHardwareUnspecifiedError;
    if (streaming->split && devices[0].rate != devices[1].rate) sync_errors++;
    active++;
    return noErr;
}

static OSStatus fake_stop(AudioObjectID id, AudioDeviceIOProcID proc)
{
    (void)id; (void)proc;
    stops++;
    if (active) active--;
    if (!active) streaming = NULL;
    return noErr;
}

static OSStatus fake_destroy(AudioObjectID id, AudioDeviceIOProcID proc)
{
    (void)id; (void)proc;
    destroys++;
    if (!active) streaming = NULL;
    return noErr;
}

static int fake_sleep(useconds_t duration)
{
    if (active && streaming && duration == 2000000) {
        uint64_t settled = (uint64_t)(SETTLE_SECONDS * devices[0].rate);
        atomic_store(&streaming->captured, settled);
        atomic_store(&streaming->cycles, 1);
    }
    if (active && streaming && duration == 5000) {
        memcpy(streaming->capture, streaming->plan,
               (size_t)streaming->plan_frames * CHANNELS * sizeof(float));
        atomic_store(&streaming->captured, streaming->plan_frames);
        atomic_store(&streaming->consumed, streaming->plan_frames);
    }
    return 0;
}

static void reset(void)
{
    memset(devices, 0, sizeof devices);
    devices[0].rate = devices[0].original_rate = 48000;
    devices[1].rate = devices[1].original_rate = 44100;
    devices[0].buffer = devices[0].original_buffer = 512;
    devices[1].buffer = devices[1].original_buffer = 256;
    writes = queries = creates = starts = stops = destroys = 0;
    fail_create = fail_start = active = sync_errors = restore_while_active = 0;
    no_rates = false; streaming = NULL;
    gChecks = gFailures = 0; gOutputPair = 0;
    optind = 1; optreset = 1; opterr = 0;
    unsetenv("EMU_DEVICE");
}

static void restored(void)
{
    check(devices[0].rate == 48000 && devices[0].buffer == 512 && devices[0].pending_rate == 0,
          "playback rate/buffer and any pending rate are restored");
    check(devices[1].rate == 44100 && devices[1].buffer == 256 && devices[1].pending_rate == 0,
          "external capture rate/buffer and any pending rate are restored");
    check(active == 0 && restore_while_active == 0, "all streams stop before restoration");
    check(sync_errors == 0, "external capture matches playback at every stream start");
}

static int command(const char* const* args)
{
    char* argv[20];
    int argc = 0;
    while (args[argc]) { argv[argc] = (char*)args[argc]; argc++; }
    argv[argc] = NULL;
    return loopback_main(argc, argv);
}

int main(void)
{
    const char* const smoke[] = {"hal-loopback", "-r", "96000", "-b", "128", "smoke", NULL};
    const char* const split[] = {"hal-loopback", "-r", "96000", "-b", "128", "-i", "External", "smoke", NULL};
    reset();
    const char* const invalid[] = {"hal-loopback", "-r", "96000", "-b", "128", "unknown", NULL};
    check(command(invalid) == 2 && queries == 0 && writes == 0, "invalid command is rejected before querying/changing devices");
    reset(); devices[1].fail_snapshot = true;
    check(command(split) == 1 && writes == 0, "both snapshots are saved before either device changes");
    reset();
    check(command(smoke) == 0, "successful smoke command returns success"); restored();
    check(creates == 1 && starts == 1 && stops == 1 && destroys == 1, "successful stream is stopped and destroyed");
    reset(); devices[0].rate_changes_buffer = true;
    const char* const rate_only[] = {"hal-loopback", "-r", "96000", "smoke", NULL};
    check(command(rate_only) == 0 && devices[0].buffer_writes == 1,
          "rate-only testing restores its implicit buffer change after restoring the rate"); restored();
    reset(); devices[0].fail_buffer = true;
    check(command(smoke) == 1 && creates == 0, "buffer setup failure aborts before opening a stream"); restored();
    reset(); devices[0].ignore_rate = true;
    check(command(smoke) == 1 && devices[0].rate_writes == 2, "rate read-back timeout forces a restoring SET even while GET still shows the original"); restored();
    reset(); devices[0].ignore_buffer = true;
    check(command(smoke) == 1 && creates == 0, "an ignored successful buffer SET fails read-back"); restored();
    reset();
    check(command(split) == 0, "external capture smoke command succeeds"); restored();
    check(creates == 2 && starts == 2 && stops == 2 && destroys == 2, "both external-capture streams are stopped and destroyed");
    reset(); devices[1].fail_rate = true;
    check(command(split) == 1 && creates == 0, "capture setup failure restores both devices before any stream"); restored();
    reset(); fail_create = 2;
    check(command(split) == 1 && destroys == 1, "capture IOProc creation failure destroys the playback IOProc"); restored();
    reset(); fail_start = 2;
    check(command(split) == 1 && stops == 1 && destroys == 2, "playback start failure stops capture and destroys both IOProcs"); restored();
    reset(); devices[0].fail_restore_rate = true;
    check(command(split) == 1, "rate restoration failure is a command failure");
    check(devices[1].rate == 44100 && devices[0].buffer == 512, "one restoration failure does not skip other settings/devices");
    reset(); devices[0].fail_restore_buffer = true;
    check(command(smoke) == 1 && devices[0].rate == 48000, "buffer restoration failure is reported after restoring the rate");
    reset(); devices[0].ignore_restore_buffer = true;
    check(command(smoke) == 1 && devices[0].buffer == 128, "a successful but ignored restoring buffer SET cannot report success");
    reset(); devices[1].fail_restore_rate = true;
    check(command(split) == 1 && devices[0].rate == 48000 && devices[0].buffer == 512,
          "capture restoration failure does not skip playback restoration");
    reset(); fail_create = 1;
    const char* const prime[] = {"hal-loopback", "-r", "192000", "smoke", NULL};
    check(command(prime) == 1 && creates == 1 && gFailures == 0, "failed priming is propagated even without an analyser verdict"); restored();
    reset();
    const char* const sweep[] = {"hal-loopback", "-s", "1", "-i", "External", "sweep", NULL};
    check(command(sweep) == 0 && starts == 8, "sweep synchronizes both devices at each rate and runs both measurements"); restored();
    reset(); no_rates = true;
    check(command(sweep) == 1 && creates == 0, "an unavailable sweep rate list cannot pass without running a test"); restored();
    printf("Loopback settings: %u checks, %u failures.\n", checks, failures);
    return failures ? 1 : 0;
}
