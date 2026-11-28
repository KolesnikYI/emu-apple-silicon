/* Issue #7: exercise the production completion/submit handlers against an
 * in-memory USB interface. No device is opened and no driver is installed.
 * Including the implementation keeps the static handlers under test real.
 * A queued request owns its buffers until its simulated completion is delivered.
 */
#include <assert.h>
#include "../../driver/usb_engine.c"

static unsigned submissions, duplicate_submissions;
static Request* owned[2 * MAX_REQUESTS];
static unsigned owned_count;
static unsigned failed;
static CFRunLoopTimerRef abort_timer;
static bool stale_always;
static void complete(Request* req, bool capture, IOReturn result);
static void release_timer(void);

static bool is_capture(Request* r)
{
    for (unsigned i = 0; i < r->engine->num_requests; i++)
        if (r == &r->engine->in_requests[i]) return true;
    return false;
}

static void deliver_aborts(CFRunLoopTimerRef timer, void* context)
{
    (void)timer; (void)context;
    unsigned count = owned_count;
    Request* snapshot[2 * MAX_REQUESTS];
    memcpy(snapshot, owned, count * sizeof(*owned));
    for (unsigned i = 0; i < count; i++)
        complete(snapshot[i], is_capture(snapshot[i]), kIOReturnAborted);
}

static IOReturn fake_abort(void* self, UInt8 pipe)
{
    (void)self; (void)pipe;
    if (abort_timer && !CFRunLoopTimerIsValid(abort_timer)) release_timer();
    if (!abort_timer) {
        /* Longer than the old 50 ms drain, dispatched on the real CF run loop. */
        abort_timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.075,
                           0, 0, 0, deliver_aborts, NULL);
        CFRunLoopAddTimer(CFRunLoopGetCurrent(), abort_timer, kCFRunLoopDefaultMode);
    }
    return kIOReturnSuccess;
}

static IOReturn fake_bus_time(void* self, UInt64* frame, AbsoluteTime* at)
{
    (void)self;
    *frame = 1000;
    uint64_t now = mach_absolute_time();
    at->hi = (uint32_t)(now >> 32); at->lo = (uint32_t)now;
    return kIOReturnSuccess;
}

static void release_timer(void)
{
    if (abort_timer) { CFRunLoopTimerInvalidate(abort_timer); CFRelease(abort_timer); }
    abort_timer = NULL;
}


static IOReturn fake_submit(void* self, UInt8 pipe, void* buffer, UInt64 start,
                           UInt32 count, UInt32 update,
                           IOUSBLowLatencyIsocFrame* frames,
                           IOAsyncCallback1 callback, void* refcon)
{
    (void)self; (void)pipe; (void)buffer; (void)start;
    (void)count; (void)update; (void)frames; (void)callback;
    submissions++;
    Request* request = refcon;
    if (stale_always && request == &request->engine->out_requests[1])
        return kIOReturnIsoTooOld;

    for (unsigned i = 0; i < owned_count; i++) {
        if (owned[i] == refcon) {
            duplicate_submissions++;
            return kIOReturnBusy;
        }
    }
    assert(owned_count < sizeof(owned) / sizeof(*owned));
    owned[owned_count++] = refcon;
    return kIOReturnSuccess;
}

static void complete(Request* req, bool capture, IOReturn result)
{
    unsigned i;
    for (i = 0; i < owned_count && owned[i] != req; i++) {}
    assert(i < owned_count);
    owned[i] = owned[--owned_count];
    for (unsigned j = 0; j < req->engine->entries_per_request; j++) {
        req->frames[j].frStatus = result;
        req->frames[j].frActCount = result == kIOReturnSuccess
                                     ? req->frames[j].frReqCount : 0;
    }
    if (req == &req->engine->fb_requests[0]) feedback_complete(req, result, NULL);
    else if (capture) capture_complete(req, result, NULL);
    else playback_complete(req, result, NULL);
}

static Engine* fixture(bool capture)
{
    static IOUSBInterfaceInterface500 vtable;
    static IOUSBInterfaceInterface500* interface = &vtable;
    vtable.LowLatencyReadIsochPipeAsync = fake_submit;
    vtable.LowLatencyWriteIsochPipeAsync = fake_submit;
    vtable.AbortPipe = fake_abort;
    vtable.GetBusFrameNumber = fake_bus_time;
    Engine* e = emu_engine_create(0x3f04, 0);
    assert(e);
    submissions = duplicate_submissions = owned_count = 0;
    stale_always = false;
    release_timer();
    e->out_intf = &interface;
    e->in_intf = capture ? &interface : NULL;
    e->num_requests = 2;
    e->out_pipe = 1; e->in_pipe = 1;
    e->entries_per_ms = 1;
    e->entries_per_request = 2;
    e->nominal_frames = 48;
    e->sample_rate = 48000;
    e->bytes_per_frame = 6;
    e->input_bytes_per_frame = 6;
    e->out_max = e->in_max = 288;
    e->next_in_frame = e->next_out_frame = 1000;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    e->ticks_per_ms = 1000000ull * tb.denom / tb.numer;
    e->feedback = emu_feedback_init(e->feedback_storage);
    e->ts_filter = emu_ts_filter_init(e->ts_filter_storage,
                                      mach_absolute_time(), REQUEST_MS * e->ticks_per_ms);
    assert(e->feedback && e->ts_filter);
    emu_feedback_set_nominal(e->feedback, 48000, 1000000);
    for (unsigned i = 0; i < e->num_requests; i++) {
        Request* requests[] = { &e->out_requests[i], &e->in_requests[i] };
        for (unsigned j = 0; j < 2; j++) {
            requests[j]->engine = e;
            requests[j]->buffer = calloc(2, 288);
            requests[j]->frames = calloc(2, sizeof(IOUSBLowLatencyIsocFrame));
            assert(requests[j]->buffer && requests[j]->frames);
        }
    }
    return e;
}

static void dispose(Engine* e)
{
    /* No real controller owns these allocations. Discard the fake queue; do
     * not call hardware teardown on the deliberately incomplete vtable. */
    owned_count = 0;
    release_timer();
    for (unsigned i = 0; i < e->num_requests; i++) {
        free(e->out_requests[i].buffer); free(e->out_requests[i].frames);
        free(e->in_requests[i].buffer); free(e->in_requests[i].frames);
    }
    free(e->fb_requests[0].buffer); free(e->fb_requests[0].frames);
    e->out_intf = e->in_intf = NULL;
    emu_engine_destroy(e);
}

static void check(bool ok, const char* description)
{
    printf("  %s %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok) failed++;
}

static void abort_case(bool capture, bool stopping, bool faulted)
{
    Engine* e = fixture(capture);
    Request* r = capture ? &e->in_requests[0] : &e->out_requests[0];
    IOReturn kr = capture ? submit_capture(r) : submit_playback(r);
    assert(kr == kIOReturnSuccess);
    atomic_store(&e->stopping, stopping);
    atomic_store(&e->faulted, faulted);
    uint64_t before = capture ? atomic_load(&e->frames_captured)
                              : atomic_load(&e->frames_played);
    printf("\n%s abort: stopping=%d, faulted=%d\n",
           capture ? "Capture" : "Playback", stopping, faulted);
    /* The controller returns an entirely cancelled, never-played request. */
    complete(r, capture, kIOReturnAborted);
    uint64_t after = capture ? atomic_load(&e->frames_captured)
                             : atomic_load(&e->frames_played);
    printf("  observed: frame count +%llu, callback submissions %u, pending %u\n",
           (unsigned long long)(after - before), submissions - 1, owned_count);
    check(after == before, "cancelled future intervals do not advance the audio timeline");
    check(submissions == 1, "abort completion does not restart the cancelled request");
    if (!stopping && !faulted) {
        /* This is the next action of the startup retry's queue loop: submit
         * slot zero again. The mock detects reuse while the callback's new
         * transfer still owns the same Request and frame-list buffer. */
        (void)(capture ? submit_capture(r) : submit_playback(r));
        check(duplicate_submissions == 0, "next startup submission does not reuse an owned request");
    }
    dispose(e);
}

static void startup_retry(bool capture)
{
    Engine* e = fixture(capture);
    const uint64_t resume = 123456;
    atomic_store(&e->frames_played, resume);
    emu_engine_inject_fault(e, EMU_FAULT_STARTUP_STALE);
    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    IOReturn kr = queue_initial_requests(e, resume);
    printf("\nDelayed startup retry (%s)\n", capture ? "duplex" : "playback only");
    check(kr == kIOReturnSuccess, "one-shot stale startup recovers");
    check(CFAbsoluteTimeGetCurrent() - start >= 0.070,
          "retry waits for callbacks delayed beyond the old 50 ms timeout");
    check(e->schedule_lead_ms == 16, "adaptive startup lead is preserved");
    check(e->out_requests[0].data_frame_start == resume &&
          e->out_cursor == resume + 192 && atomic_load(&e->frames_played) == resume,
          "rebuilt map and frame anchor share the original resume point");
    check(atomic_load(&e->timeline_frames) == resume && e->in_cursor == resume,
          "cancelled callbacks did not advance either cursor or the published timeline");
    check(duplicate_submissions == 0 && e->pending_requests == owned_count &&
          owned_count == (capture ? 4u : 2u), "rebuilt queue owns each request exactly once");
    check(atomic_load(&e->fault_mode) == EMU_FAULT_NONE,
          "startup fault is consumed once");
    release_timer();
    quiesce(e);
    check(owned_count == 0 && e->pending_requests == 0,
          "final drain returns every outstanding request");
    dispose(e);
}

static void ownership_guard(void)
{
    Engine* e = fixture(false);
    Request* r = &e->out_requests[0];
    assert(submit_playback(r) == kIOReturnSuccess);
    memset(r->buffer, 0x5a, 576);
    uint64_t cursor = e->out_cursor;
    puts("\nOutstanding request guard");
    check(submit_playback(r) == kIOReturnBusy && submissions == 1 &&
          e->out_cursor == cursor && ((uint8_t*)r->buffer)[0] == 0x5a,
          "duplicate submit is refused before buffer writes or timeline changes");
    quiesce(e);
    dispose(e);
}

static void exhausted_retries(void)
{
    Engine* e = fixture(true);
    stale_always = true;
    puts("\nExhausted setup retries");
    check(queue_initial_requests(e, 0) == kIOReturnIsoTooOld,
          "persistent stale startup returns failure after bounded retries");
    check(e->schedule_lead_ms == 256 && duplicate_submissions == 0,
          "all four attempts preserve exclusive request ownership");
    quiesce(e);
    check(e->pending_requests == 0 && owned_count == 0,
          "partial queue on final failure drains before cleanup");
    dispose(e);
}

static void feedback_drain(void)
{
    Engine* e = fixture(false);
    e->fb_pipe = e->fb_abort_pipe = 2;
    e->fb_entries_per_request = 2;
    e->fb_max = 4;
    Request* r = &e->fb_requests[0];
    r->engine = e;
    r->buffer = calloc(2, 4);
    r->frames = calloc(2, sizeof(*r->frames));
    puts("\nFeedback drain");
    check(submit_feedback(r) == kIOReturnSuccess, "feedback request is tracked");
    e->fb_pipe = 0; /* disabled after another feedback submission failed */
    quiesce(e);
    check(owned_count == 0 && e->pending_requests == 0 && submissions == 1,
          "disabled feedback endpoint still returns outstanding ownership");
    dispose(e);
}

static void partial_setup_cleanup(void)
{
    Engine* e = emu_engine_create(0x3f04, 0);
    CFRunLoopSourceContext context = {0};
    e->out_source = CFRunLoopSourceCreate(NULL, 0, &context);
    assert(e->out_source && !e->run_loop);
    teardown(e); /* capture source creation failed before run_loop was set */
    check(!e->out_source, "partial setup releases source without a published run loop");
    emu_engine_inject_fault(e, EMU_FAULT_STARTUP_STALE);
    EmuEngineStats stats;
    emu_engine_stats(e, &stats);
    check(stats.fault_mode == EMU_FAULT_STARTUP_STALE,
          "idle diagnostics report the armed startup fault");
    emu_engine_destroy(e);
}

/* The written/bound comparison the hardware suites assert, against the real
 * write path: a reading taken while Core Audio is in the middle of a write
 * must not show that write as handed over but not bound, or bound but not
 * handed over. Before the books were read as of one moment this failed about
 * one reading in a few hundred, and one restart cycle in twenty on hardware. */
static _Atomic bool books_stop;
static void* books_writer(void* arg)
{
    Engine* e = arg;
    static float frames[512 * 2];
    uint64_t n = 0;
    while (!atomic_load(&books_stop)) {
        /* Mostly inside the one request the map covers; every eighth write
         * lands past it, so unmapped frames are part of the sum too. */
        emu_engine_write_output(e, frames, 512, (++n % 8) ? (n % 7) * 512 : 8192);
    }
    return NULL;
}

/* A probe resets its counter window while audio is running. A coherent read
 * cannot recover a frame if the reset itself split the accounting of a write.
 * Join the writer before reading so even the last publication has settled. */
static void* reset_window_writer(void* arg)
{
    const float frame[2] = {0};
    while (!atomic_load(&books_stop))
        emu_engine_write_output(arg, frame, 1, 0);
    return NULL;
}

static void check_reset_window(Engine* e)
{
    atomic_store(&e->bind_gate, 0);
    for (unsigned trial = 0; trial < 300; trial++) {
        atomic_store(&books_stop, false);
        pthread_t writer;
        if (pthread_create(&writer, NULL, reset_window_writer, e) != 0) {
            check(false, "could create writer for counter reset");
            return;
        }
        usleep(100);
        for (unsigned i = 0; i < 3000; i++) emu_engine_reset_counters(e);
        atomic_store(&books_stop, true);
        pthread_join(writer, NULL);
        EmuEngineStats st = {0};
        emu_engine_stats(e, &st);
        if (st.frames_offered != st.frames_bound + st.unmapped_frames) {
            printf("    after writer joined: %llu offered, %llu bound, %llu unmapped\n",
                   st.frames_offered, st.frames_bound, st.unmapped_frames);
            check(false, "reset preserves the accounting of a concurrent write");
            return;
        }
    }
    check(true, "reset preserves the accounting of a concurrent write");
}

static void output_books(void)
{
    puts("Output books read during writes");
    Engine* e = emu_engine_create(0x3f04, 0);
    assert(e);
    static float frames[512 * 2];
    EmuEngineStats st;

    emu_engine_write_output(e, frames, 512, 0);
    emu_engine_stats(e, &st);
    check(st.frames_refused == 512 && st.frames_offered == 0 && st.frames_bound == 0,
          "a write with no session is counted as refused, not lost from the count");

    uint8_t* buffer = calloc(4096, 6);
    atomic_store(&e->bind_map[0].buffer, buffer);
    atomic_store(&e->bind_map[0].frame_start, 0);
    atomic_store(&e->bind_map[0].frame_end, 4096);
    atomic_store(&e->bind_count, 1);
    atomic_store(&e->bind_bpf, 6);
    atomic_store(&e->bind_gate, 0);
    atomic_store(&e->running, true);

    pthread_t writer;
    pthread_create(&writer, NULL, books_writer, e);
    unsigned torn = 0, readings = 0;
    uint64_t last = 0;
    bool moved = false;
    /* The writer may not have been scheduled yet; readings of a counter
     * nobody is moving prove nothing. */
    while (atomic_load(&e->bind_offered) < 64 * 512) usleep(100);
    for (; readings < 20000; readings++) {
        emu_engine_stats(e, &st);
        if (st.frames_offered != st.frames_bound + st.unmapped_frames) torn++;
        if (st.frames_offered != last) moved = true;
        last = st.frames_offered;
    }
    atomic_store(&books_stop, true);
    pthread_join(writer, NULL);
    printf("    %u readings, %u torn, %llu frames offered\n", readings, torn,
           (unsigned long long)last);
    check(torn == 0 && moved, "every reading has offered == bound + unmapped");
    emu_engine_stats(e, &st);
    check(st.unmapped_frames > 0 && st.unmapped_ahead == st.unmapped_frames && st.frames_refused == 512,
          "frames no request covered stay visible as unmapped");

    atomic_store(&e->bind_gate, BIND_GATE_CLOSED);
    emu_engine_write_output(e, frames, 512, 0);
    EmuEngineStats after;
    emu_engine_stats(e, &after);
    check(after.frames_refused == st.frames_refused + 512 && after.frames_bound == st.frames_bound,
          "a write turned away mid-session is refused and visible");
    check_reset_window(e);
    atomic_store(&e->running, false);
    atomic_store(&e->bind_count, 0);
    emu_engine_destroy(e);
    free(buffer);
}

static EmuAltSetting audio_alt(uint8_t interface, uint8_t channels, uint8_t interval)
{
    return (EmuAltSetting){
        .interface_number = interface,
        .data_endpoint = interface == 1 ? 0x01 : 0x82,
        .channels = channels,
        .subframe_size = 3,
        .bit_resolution = 24,
        .sample_rate = 96000,
        .interval = interval,
    };
}

static void paired_alternate_settings(void)
{
    puts("\nAsymmetric audio alternate settings");
    EmuDeviceModel model = { .num_alt_settings = 5 };
    model.alt_settings[0] = audio_alt(2, 2, 4);
    model.alt_settings[1] = audio_alt(1, 4, 3);
    model.alt_settings[2] = audio_alt(2, 2, 3);
    model.alt_settings[3] = audio_alt(1, 2, 4);
    model.alt_settings[4] = audio_alt(1, 4, 4);
    model.alt_settings[4].bit_resolution = 16; /* a larger interval with the wrong format */
    const EmuAltSetting *out = NULL, *input = NULL;

    check(select_stream_alts(&model, 96000, 4, true, &out, &input)
          && out == &model.alt_settings[1] && input == &model.alt_settings[2],
          "quad output chooses the matching short capture interval, not the longest capture alt");
    check(select_stream_alts(&model, 96000, 2, true, &out, &input)
          && out->interval == 4 && input->interval == 4,
          "stereo retains the largest common service interval");

    model.alt_settings[2].interval = 2;
    check(!select_stream_alts(&model, 96000, 4, true, &out, &input) && !out && !input,
          "individually valid directions without a common interval are refused");
    check(select_stream_alts(&model, 96000, 4, false, &out, &input)
          && out == &model.alt_settings[1] && !input,
          "playback alone does not require a capture alternate setting");
    check(!select_stream_alts(&model, 192000, 4, false, &out, &input),
          "the selector does not substitute a different rate or channel count");
}

static void captured_alternate_settings(void)
{
    puts("\nCaptured device alternate settings");
    static const struct {
        uint16_t product;
        const char* path;
    } fixtures[] = {
        {0x3f19, "captures/descriptors/0204-usb-config.bin"},
        {0x3f04, "captures/descriptors/0404-usb-config.bin"},
        {0x3f0a, "captures/descriptors/tracker-pre-config.bin"},
    };
    static const uint32_t rates[] = {44100, 48000, 88200, 96000, 176400, 192000};
    for (size_t i = 0; i < sizeof fixtures / sizeof fixtures[0]; i++) {
        uint8_t bytes[4096];
        FILE* file = fopen(fixtures[i].path, "rb");
        if (!file) {
            perror(fixtures[i].path);
            check(false, "captured USB descriptor can be opened");
            continue;
        }
        size_t count = fread(bytes, 1, sizeof bytes, file);
        bool read_ok = !ferror(file) && feof(file);
        fclose(file);
        EmuDeviceModel model;
        if (!read_ok || emu_parse_config_descriptor(bytes, (uint32_t)count, &model) != 0) {
            check(false, "captured USB descriptor parses completely");
            continue;
        }
        for (size_t j = 0; j < sizeof rates / sizeof rates[0]; j++) {
            uint32_t rate = rates[j];
            uint32_t channels = fixtures[i].product == 0x3f19 && rate <= 96000 ? 4 : 2;
            uint8_t interval = rate > 96000 || (channels == 4 && rate > 48000) ? 3 : 4;
            for (unsigned duplex = 0; duplex < 2; duplex++) {
                const EmuAltSetting *out = NULL, *input = NULL;
                bool ok = select_stream_alts(&model, rate,
                              emu_output_channels(fixtures[i].product, rate), duplex, &out, &input);
                char description[160];
                snprintf(description, sizeof description,
                         "%04x at %u Hz selects %u OUT%s, interval %u",
                         fixtures[i].product, rate, channels,
                         duplex ? " / 2 IN" : " only", interval);
                check(ok && out && out->channels == channels && out->interval == interval
                      && out->sample_rate == rate && out->data_endpoint == 0x01
                      && (duplex ? input && input->channels == 2 && input->interval == interval
                                   && input->sample_rate == rate && input->data_endpoint == 0x82
                                 : !input), description);
            }
        }
    }
}

static void quad_output_binding(void)
{
    puts("\nFour-channel playback binding");
    static const float samples[12] = {
        1, -1, 0.5f, -0.5f, 0.25f, -0.25f, 2, -2, 0.125f, -0.125f, 0.75f, -0.75f,
    };
    static const uint8_t expected[36] = {
        0xff,0xff,0x7f, 0x01,0x00,0x80, 0xff,0xff,0x3f, 0x01,0x00,0xc0,
        0xff,0xff,0x1f, 0x01,0x00,0xe0, 0xff,0xff,0x7f, 0x01,0x00,0x80,
        0xff,0xff,0x0f, 0x01,0x00,0xf0, 0xff,0xff,0x5f, 0x01,0x00,0xa0,
    };
    uint8_t packed[38];
    memset(packed, 0xa5, sizeof packed);
    emu_pack_s24_channels(packed + 1, samples, 3, 1.0f, 4);
    check(memcmp(packed + 1, expected, sizeof expected) == 0
          && packed[0] == 0xa5 && packed[37] == 0xa5,
          "packing preserves all four channels and clips without overrunning the output");

    emu_pack_s24_channels(packed + 1, samples, 1, 0.5f, 4);
    static const uint8_t half_gain[12] = {
        0xff,0xff,0x3f, 0x01,0x00,0xc0, 0xff,0xff,0x1f, 0x01,0x00,0xe0,
    };
    check(memcmp(packed + 1, half_gain, sizeof half_gain) == 0,
          "software gain applies to every channel in a four-channel frame");

    Engine* e = emu_engine_create(0x3f19, 0);
    assert(e);
    uint8_t first[26], second[26];
    memset(first, 0xa5, sizeof first);
    memset(second, 0xa5, sizeof second);
    bind_publish(e, 0, first + 1, 10, 12);
    bind_publish(e, 1, second + 1, 12, 14);
    atomic_store(&e->bind_bpf, 12);
    atomic_store(&e->bind_count, 2);
    atomic_store(&e->bind_gate, 0);
    atomic_store(&e->running, true);
    emu_engine_write_output(e, samples, 3, 11);
    check(memcmp(first + 13, expected, 12) == 0
          && memcmp(second + 1, expected + 12, 24) == 0,
          "a write crossing USB requests advances the source by four samples per frame");
    bool intact = first[25] == 0xa5 && second[0] == 0xa5 && second[25] == 0xa5;
    for (unsigned i = 0; i < 13; i++) intact = intact && first[i] == 0xa5;
    check(intact, "binding leaves unwritten frames and surrounding bytes untouched");
    EmuEngineStats stats = {0};
    emu_engine_stats(e, &stats);
    check(stats.frames_offered == 3 && stats.frames_bound == 3 && stats.unmapped_frames == 0,
          "four-channel playback accounts sample frames, not channel samples");
    atomic_store(&e->running, false);
    atomic_store(&e->bind_count, 0);
    emu_engine_destroy(e);
}

static void stereo_capture_with_quad_output(void)
{
    puts("\nStereo capture beside four-channel playback");
    Engine* e = fixture(true);
    e->sample_rate = 96000;
    e->bytes_per_frame = 12;
    e->input_bytes_per_frame = 6;
    e->entries_per_ms = 2;
    e->entries_per_request = 4;
    e->in_max = 292;  /* 48 stereo S24 frames plus the short-interval header */
    Request* r = &e->in_requests[0];
    r->buffer = realloc(r->buffer, 4 * e->in_max);
    r->frames = realloc(r->frames, 4 * sizeof(*r->frames));
    assert(r->buffer && r->frames);
    memset(r->buffer, 0, 4 * e->in_max);
    emu_feedback_set_nominal(e->feedback, 96000, 500000);
    for (unsigned i = 0; i < 4; i++) {
        uint8_t* p = (uint8_t*)r->buffer + i * e->in_max;
        p[0] = 0x24; p[1] = 0x01; /* packet length, not audio */
        p[4] = 0xff; p[5] = 0xff; p[6] = 0x7f;
        p[7] = 0x01; p[8] = 0x00; p[9] = 0x80;
    }
    assert(submit_capture(r) == kIOReturnSuccess);
    complete(r, true, kIOReturnSuccess);
    check(atomic_load(&e->frames_captured) == 192 && e->in_cursor == 192,
          "capture counts frames using its six-byte stride, independent of playback's twelve");
    check(emu_feedback_depth(e->feedback) == 4 && emu_feedback_next(e->feedback, 0) == 48,
          "each half-millisecond capture packet feeds one correctly sized playback packet");
    bool decoded = true;
    for (unsigned i = 0; i < 4; i++) {
        unsigned slot = i * 48 * EMU_RING_CHANNELS;
        decoded = decoded && e->in_ring->data[slot] > 0.99f && e->in_ring->data[slot + 1] < -0.99f;
    }
    check(decoded, "the stereo decoder skips each short-interval packet header");
    dispose(e);
}

static unsigned headphone_opens, headphone_closes, headphone_requests;
static IOUSBDevRequestTO headphone_request;
static uint8_t headphone_payload[2];
static bool headphone_transfer_fails;

static IOReturn fake_headphone_open(void* self)
{
    (void)self;
    headphone_opens++;
    return kIOReturnSuccess;
}

static IOReturn fake_headphone_close(void* self)
{
    (void)self;
    headphone_closes++;
    return kIOReturnSuccess;
}

static IOReturn fake_headphone_request(void* self, IOUSBDevRequestTO* req)
{
    (void)self;
    headphone_requests++;
    headphone_request = *req;
    assert(req->wLength == 2);
    memcpy(headphone_payload, req->pData, 2);
    return headphone_transfer_fails ? kIOReturnNotResponding : kIOReturnSuccess;
}

static void headphone_routing(void)
{
    puts("\n0204 headphone source control");
    static IOUSBDeviceInterface500 vtable;
    static IOUSBDeviceInterface500* device = &vtable;
    vtable.USBDeviceOpen = fake_headphone_open;
    vtable.USBDeviceClose = fake_headphone_close;
    vtable.DeviceRequestTO = fake_headphone_request;
    EmuDeviceModel model = { .control_interface = 2, .num_extension_units = 1 };
    model.extension_units[0] = (EmuExtensionUnit){
        .unit_id = 37, .extension_code = EMU_XU_DIGITAL_IO_STATUS, .controls = 1u << 3,
    };
    Engine* e = emu_engine_create(0x3f19, 0);
    assert(e);
    e->device = &device;
    headphone_opens = headphone_closes = headphone_requests = 0;
    headphone_transfer_fails = false;
    check(e->headphone_source == EMU_0204_HEADPHONES_MAIN
          && emu_engine_set_headphone_source(e, EMU_0204_HEADPHONES_AUX),
          "headphones default to main and can cache auxiliary while idle");
    e->requested_rate = 96000;
    check(set_headphone_source(e, &model)
          && headphone_request.bmRequestType == 0x21 && headphone_request.bRequest == 0x01
          && headphone_request.wValue == 0x0400 && headphone_request.wIndex == 0x2502
          && headphone_payload[0] == 1 && headphone_payload[1] == 2,
          "auxiliary SET_CUR uses the descriptor's XU and control interface with the two-byte payload");
    e->requested_rate = 192000;
    check(set_headphone_source(e, &model) && headphone_payload[1] == 1
          && e->headphone_source == EMU_0204_HEADPHONES_AUX,
          "high-rate stereo selects main without overwriting the desired auxiliary route");
    e->requested_rate = 48000;
    check(set_headphone_source(e, &model) && headphone_payload[1] == 2
          && headphone_requests == 3 && headphone_opens == 3 && headphone_closes == 3,
          "returning below 96 kHz restores auxiliary with one SET and no GET per setup");

    model.extension_units[0].controls = 0;
    check(!set_headphone_source(e, &model) && headphone_requests == 3,
          "an unadvertised headphone control is refused before USB access");
    model.extension_units[0].controls = 1u << 3;
    headphone_transfer_fails = true;
    check(!set_headphone_source(e, &model) && headphone_opens == 4 && headphone_closes == 4,
          "a failed headphone SET is surfaced and still releases the device");
    atomic_store(&e->running, true);
    check(!emu_engine_set_headphone_source(e, EMU_0204_HEADPHONES_MAIN)
          && e->headphone_source == EMU_0204_HEADPHONES_AUX,
          "the cached headphone route cannot change during a stream");
    atomic_store(&e->running, false);
    check(!emu_engine_set_headphone_source(e, 2), "invalid headphone sources are refused");
    e->device = NULL;
    emu_engine_destroy(e);

    e = emu_engine_create(0x3f04, 0);
    assert(e);
    check(emu_engine_set_headphone_source(e, EMU_0204_HEADPHONES_MAIN)
          && !emu_engine_set_headphone_source(e, EMU_0204_HEADPHONES_AUX)
          && set_headphone_source(e, &model) && headphone_requests == 4,
          "other models accept the default without sending a 0204 vendor control");
    emu_engine_destroy(e);
}

int main(void)
{
    Engine* e = fixture(false);
    assert(submit_playback(&e->out_requests[0]) == kIOReturnSuccess);
    complete(&e->out_requests[0], false, kIOReturnSuccess);
    puts("Normal completion control");
    check(atomic_load(&e->frames_played) == 96 && submissions == 2,
          "successful playback accounts frames and replenishes the queue");
    dispose(e);
    for (unsigned capture = 0; capture < 2; capture++) {
        abort_case(capture, false, false); /* startup retry */
        abort_case(capture, false, true);  /* recovery drain */
        abort_case(capture, true, false);  /* ordinary StopIO */
    }
    partial_setup_cleanup();
    ownership_guard();
    startup_retry(false);
    startup_retry(true);
    exhausted_retries();
    feedback_drain();
    output_books();
    paired_alternate_settings();
    captured_alternate_settings();
    quad_output_binding();
    stereo_capture_with_quad_output();
    headphone_routing();
    printf("\n%u invariant failures.\n", failed);
    return failed ? 1 : 0;
}
