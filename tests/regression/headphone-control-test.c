/* Exercise emu-probe's real headphone command with a fake control endpoint.
 * In particular, a device can apply SET_CUR before its completion times out:
 * an error must still attempt to restore the source read before the write.
 * No USB device is discovered or opened by this test.
 */
#define main emu_probe_program_main
#include "../../tools/emu-probe/main.c"
#undef main

typedef enum {
    kNormal,
    kSetAppliedThenTimeout,
    kSetRejected,
    kReadMismatch,
    kReadUnknown,
    kReadShort,
    kReadFailed,
    kRestoreFailed,
    kRestoreReadFailed,
    kInitialUnknown,
    kInitialShort,
    kInitialFailed,
} Failure;

static struct {
    Failure failure;
    uint8_t source;
    unsigned opens, closes, source_gets, source_sets, clock_gets;
    uint8_t writes[4];
    bool open, bad_request;
} usb;
static uint8_t descriptor[4096];
static unsigned checks, failures;

static void check(bool ok, const char* scenario, const char* claim)
{
    checks++;
    if (!ok) {
        failures++;
        fprintf(stderr, "FAIL %s: %s\n", scenario, claim);
    }
}

static IOReturn fake_config(void* self, UInt8 index, IOUSBConfigurationDescriptorPtr* out)
{
    (void)self;
    if (index != 0) return kIOReturnBadArgument;
    *out = (IOUSBConfigurationDescriptorPtr)descriptor;
    return kIOReturnSuccess;
}

static IOReturn fake_open(void* self)
{
    (void)self;
    usb.opens++;
    usb.bad_request |= usb.open;
    usb.open = true;
    return kIOReturnSuccess;
}

static IOReturn fake_close(void* self)
{
    (void)self;
    usb.closes++;
    usb.bad_request |= !usb.open;
    usb.open = false;
    return kIOReturnSuccess;
}

static IOReturn bad_request(void)
{
    usb.bad_request = true;
    return kIOReturnBadArgument;
}

static IOReturn fake_request(void* self, IOUSBDevRequestTO* request)
{
    (void)self;
    if (!usb.open || !request->pData) return bad_request();
    request->wLenDone = 0;
    if (request->bmRequestType == 0xa1 && request->bRequest == 0x81 &&
        request->wValue == 0x0300 && request->wIndex == 0x0c00 && request->wLength == 1) {
        usb.clock_gets++;
        *(uint8_t*)request->pData = 1; /* 48 kHz */
        request->wLenDone = 1;
        return kIOReturnSuccess;
    }
    if (request->wValue != 0x0400 || request->wIndex != 0x0e00 || request->wLength != 2)
        return bad_request();
    uint8_t* payload = request->pData;
    if (request->bmRequestType == 0x21 && request->bRequest == 0x01) {
        if (payload[0] != 1 || (payload[1] != 1 && payload[1] != 2) ||
            usb.source_sets >= sizeof usb.writes) return bad_request();
        usb.writes[usb.source_sets++] = payload[1] - 1;
        if (usb.source_sets == 1 && usb.failure == kSetRejected) return kIOReturnTimeout;
        if (usb.source_sets == 2 && usb.failure == kRestoreFailed) return kIOReturnTimeout;
        if (usb.failure != kReadMismatch) usb.source = payload[1] - 1;
        request->wLenDone = 2;
        if (usb.source_sets == 1 && usb.failure == kSetAppliedThenTimeout) return kIOReturnTimeout;
        return kIOReturnSuccess;
    }
    if (request->bmRequestType != 0xa1 || request->bRequest != 0x81) return bad_request();
    usb.source_gets++;
    if ((usb.source_gets == 1 && usb.failure == kInitialFailed) ||
        (usb.source_gets == 2 && usb.failure == kReadFailed) ||
        (usb.source_gets == 3 && usb.failure == kRestoreReadFailed)) return kIOReturnTimeout;
    payload[0] = 1;
    payload[1] = usb.source + 1;
    request->wLenDone = 2;
    if ((usb.source_gets == 1 && usb.failure == kInitialUnknown) ||
        (usb.source_gets == 2 && (usb.failure == kReadUnknown ||
          usb.failure == kRestoreFailed || usb.failure == kRestoreReadFailed))) payload[0] = 0xff;
    if ((usb.source_gets == 1 && usb.failure == kInitialShort) ||
        (usb.source_gets == 2 && usb.failure == kReadShort)) request->wLenDone = 1;
    return kIOReturnSuccess;
}

static void run(const char* name, Failure failure, uint8_t original, int wanted,
                 int expected_rc, uint8_t final, unsigned sets, unsigned gets,
                 unsigned clocks)
{
    memset(&usb, 0, sizeof usb);
    usb.failure = failure;
    usb.source = original;
    static IOUSBDeviceInterface500 vtable = {
        .GetConfigurationDescriptorPtr = fake_config,
        .USBDeviceOpen = fake_open,
        .USBDeviceClose = fake_close,
        .DeviceRequestTO = fake_request,
    };
    static IOUSBDeviceInterface500* device = &vtable;
    gDevice = emu_device_for_product(0x3f19);
    int rc = cmd_headphones(&device, wanted);
    check(rc == expected_rc, name, "command reports success only after verified requested source");
    check(usb.source == final, name, "the final source is correct, including ambiguous SET completion");
    check(usb.source_sets == sets && usb.source_gets == gets && usb.clock_gets == clocks,
          name, "only expected control transfers are issued");
    check(usb.opens == 1 && usb.closes == 1 && !usb.open, name, "the control device is closed exactly once");
    check(!usb.bad_request, name, "requests use the descriptor's unit, selector, interface and payload");
    if (sets > 1)
        check(usb.writes[0] == wanted && usb.writes[1] == original,
              name, "a failed change restores the known original source");
}

int main(void)
{
    FILE* file = fopen("captures/descriptors/0204-usb-config.bin", "rb");
    if (!file) { perror("0204 descriptor fixture"); return 1; }
    size_t bytes = fread(descriptor, 1, sizeof descriptor, file);
    bool ok = !ferror(file) && feof(file) && bytes == 1360;
    fclose(file);
    if (!ok) { fprintf(stderr, "error: incomplete 0204 fixture\n"); return 1; }

    run("select Aux", kNormal, 0, 1, 0, 1, 1, 2, 1);
    run("select Main", kNormal, 1, 0, 0, 0, 1, 2, 1);
    run("already selected", kNormal, 1, 1, 0, 1, 0, 1, 1);
    run("read only", kNormal, 1, -1, 0, 1, 0, 1, 0);
    run("SET applied before timeout", kSetAppliedThenTimeout, 0, 1, 1, 0, 2, 2, 1);
    run("SET rejected before applying", kSetRejected, 0, 1, 1, 0, 2, 2, 1);
    run("read-back mismatch", kReadMismatch, 0, 1, 1, 0, 2, 3, 1);
    run("unknown read-back", kReadUnknown, 0, 1, 1, 0, 2, 3, 1);
    run("short read-back", kReadShort, 0, 1, 1, 0, 2, 3, 1);
    run("failed read-back", kReadFailed, 0, 1, 1, 0, 2, 3, 1);
    run("restoration SET failed", kRestoreFailed, 0, 1, 1, 1, 2, 2, 1);
    run("restoration read-back failed", kRestoreReadFailed, 0, 1, 1, 0, 2, 3, 1);
    run("unknown initial source", kInitialUnknown, 0, 1, 1, 0, 0, 1, 0);
    run("short initial source", kInitialShort, 0, 1, 1, 0, 0, 1, 0);
    run("initial source read failed", kInitialFailed, 0, 1, 1, 0, 0, 1, 0);
    printf("Headphone control: %u checks, %u failures.\n", checks, failures);
    return failures ? 1 : 0;
}
