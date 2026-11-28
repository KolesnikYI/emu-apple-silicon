/* Exercise the real loopback IO callback with in-memory Core Audio buffers.
 * No stream is opened and no device is queried. In particular, a quad output
 * buffer must carry the signal only on the selected pair without changing
 * the number of frames represented by the callback.
 */
#define main emu_loopback_program_main
#include "../../tools/hal-loopback/main.c"
#undef main

#include <limits.h>

enum { PLAN_FRAMES = 8, MAX_CALLBACK_FRAMES = 6, MAX_OUTPUT_CHANNELS = 4 };
static const float guard = 12345.25f;
static unsigned routing_checks, routing_failures;

static void routing_check(bool condition, const char* name, const char* claim)
{
    routing_checks++;
    if (!condition) {
        routing_failures++;
        fprintf(stderr, "FAIL: %s: %s\n", name, claim);
    }
}

static void route(const char* name, unsigned advertised_channels, unsigned pair,
                  int position, unsigned frames, bool first_callback)
{
    float plan_storage[PLAN_FRAMES * CHANNELS + 2];
    float output_storage[MAX_CALLBACK_FRAMES * MAX_OUTPUT_CHANNELS + 2];
    float* plan = plan_storage + 1;
    float* output = output_storage + 1;
    unsigned channels = advertised_channels ? advertised_channels : CHANNELS;
    unsigned samples = frames * channels;

    for (unsigned i = 0; i < sizeof plan_storage / sizeof *plan_storage; i++)
        plan_storage[i] = guard;
    for (unsigned i = 0; i < PLAN_FRAMES; i++) {
        plan[i * CHANNELS] = (float)(2 * i + 1) / 64.0f;
        plan[i * CHANNELS + 1] = -(float)(2 * i + 2) / 64.0f;
    }
    for (unsigned i = 0; i < sizeof output_storage / sizeof *output_storage; i++)
        output_storage[i] = guard;

    Loop loop = {
        .plan = plan,
        .plan_frames = PLAN_FRAMES,
        .split = true,
        .play_device = 11,
        .capture_device = 12,
        .out_started = !first_callback,
        .out_origin = 1000,
        .frames_min = UINT_MAX,
    };
    atomic_init(&loop.captured, 0);
    atomic_init(&loop.consumed, 0);
    atomic_init(&loop.cycles, 0);
    atomic_init(&loop.running, true);

    AudioTimeStamp timestamp = {
        .mSampleTime = first_callback ? -32 : loop.out_origin + position,
        .mFlags = kAudioTimeStampSampleTimeValid,
    };
    loop.next_out = timestamp.mSampleTime;
    AudioBufferList buffers = {
        .mNumberBuffers = 1,
        .mBuffers = {{
            .mNumberChannels = advertised_channels,
            .mDataByteSize = samples * sizeof(float),
            .mData = output,
        }},
    };
    gOutputPair = pair;
    OSStatus status = loop_proc(loop.play_device, NULL, NULL, NULL,
                                &buffers, &timestamp, &loop);
    routing_check(status == noErr, name, "callback succeeds");

    int at = first_callback ? 0 : position;
    bool available = pair + 1 < channels;
    bool correct = true;
    for (unsigned frame = 0; frame < frames; frame++) {
        for (unsigned ch = 0; ch < channels; ch++) {
            float expected = 0;
            if (available && at >= 0 && at + (int)frame < PLAN_FRAMES &&
                ch >= pair && ch < pair + CHANNELS)
                expected = plan[(at + frame) * CHANNELS + ch - pair];
            if (output[frame * channels + ch] != expected) correct = false;
        }
    }
    routing_check(correct, name, "selected channels match the plan; all others are silent");

    bool intact = output_storage[0] == guard;
    for (unsigned i = samples + 1; i < sizeof output_storage / sizeof *output_storage; i++)
        intact = intact && output_storage[i] == guard;
    routing_check(intact, name, "writes stay inside the advertised output buffer");
    routing_check(plan_storage[0] == guard &&
                  plan_storage[PLAN_FRAMES * CHANNELS + 1] == guard,
                  name, "plan canaries stay intact");

    uint64_t consumed = 0;
    if (available && at >= 0) {
        consumed = (unsigned)at + frames;
        if (consumed > PLAN_FRAMES) consumed = PLAN_FRAMES;
    }
    routing_check(atomic_load(&loop.consumed) == consumed, name,
                  "plan progress counts frames and stops at the signal end");
    routing_check(loop.frames_min == frames && loop.frames_max == frames &&
                  loop.next_out == timestamp.mSampleTime + frames,
                  name, "callback geometry uses the actual output channel count");
    routing_check(atomic_load(&loop.cycles) == 1 && atomic_load(&loop.captured) == 0,
                  name, "an output callback completes without fabricating capture");
    if (first_callback)
        routing_check(loop.out_started && loop.out_origin == -32, name,
                      "a negative absolute sample time establishes a valid origin");
}

int main(void)
{
    route("stereo main", 2, 0, 2, 5, false);
    route("quad main", 4, 0, 1, 5, false);
    route("quad auxiliary", 4, 2, 1, 5, false);
    route("auxiliary unavailable in stereo", 2, 2, 0, 5, false);
    route("auxiliary crosses signal end", 4, 2, PLAN_FRAMES - 2, 5, false);
    route("main after signal end", 4, 0, PLAN_FRAMES + 3, 5, false);
    route("callback before origin", 4, 2, -4, 5, false);
    route("first callback at negative sample time", 4, 2, 0, 5, true);
    route("unspecified channel count uses stereo", 0, 0, 1, 5, false);
    printf("Loopback routing: %u checks, %u failures.\n", routing_checks, routing_failures);
    return routing_failures ? 1 : 0;
}
