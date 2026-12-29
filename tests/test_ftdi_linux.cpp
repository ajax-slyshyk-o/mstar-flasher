#include <algorithm>
#include <array>
#include <deque>
#include <string>
#include <vector>
#include <ftdi.h>
#include <libusb.h>
#undef DEPRECATED // libftdi 1.5 and Catch2 both define this macro.
#include <catch2/catch_test_macros.hpp>
#include "mstar/transport/ftdi/ftdi_i2c.hpp"
#include "mstar/isp/mstar_isp.hpp"
#include "mpsse_model.hpp"

// Fake C APIs only: this executable does not link libusb or libftdi.
struct libusb_context {};
struct libusb_device {
    uint16_t product = 0x6010;
    uint16_t version = 0x0500;
    std::string serial = "MSTAR";
    bool accessible = true;
};
struct libusb_device_handle { libusb_device* device; };

using namespace mstar;
using mstar::ftdi::FtdiI2c;
namespace {
struct Fake : mstar::test::MpsseModel {
    libusb_context usb;
    std::vector<libusb_device> devices{libusb_device{}};
    std::vector<std::vector<uint8_t>> writes;    // synchronous: engine setup, STOP
    std::vector<std::vector<uint8_t>> submitted; // one per I2C call
    std::vector<char> calls;                     // S submit, R read, D done, C cancel
    std::string failure;
    bool restartFails = false; // MPSSE cannot be enabled again
    int openStatus = 0;
    int contexts = 0, handles = 0, lists = 0, closes = 0, opens = 0;
    int pending = 0; // submitted transfers not yet reaped
    int resets = 0;
    unsigned idleReads = 0; // reads that return only modem status first
    int maxRead = 1 << 20;
    ftdi_interface interface = INTERFACE_ANY;
    libusb_device* openedDevice = nullptr;
    // Forget everything recorded while opening.
    void quiet() { writes.clear(); submitted.clear(); calls.clear(); resets = 0; }
} fake;
struct Fixture {
    Fixture() { fake = Fake{}; }
    ~Fixture() {
        CHECK(fake.contexts == 0);
        CHECK(fake.handles == 0);
        CHECK(fake.lists == 0);
        CHECK(fake.pending == 0);
    }
};
std::vector<uint8_t> stop() {
    std::vector<uint8_t> bytes{0x80, 0, 0x11};
    for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{3}})
        for (int i = 0; i < 10; ++i) bytes.insert(bytes.end(), {0x80, value, 0x13});
    bytes.insert(bytes.end(), {0x80, 3, 0x10});
    return bytes;
}
using Transactions = std::vector<std::vector<uint8_t>>;
}

extern "C" {
ftdi_context* ftdi_new() {
    if (fake.failure == "new") return nullptr;
    ++fake.contexts;
    auto* ctx = new ftdi_context{};
    ctx->usb_ctx = &fake.usb;
    return ctx;
}
void ftdi_free(ftdi_context* ctx) {
    if (!ctx) return;
    CHECK(ctx->usb_dev == nullptr);
    --fake.contexts;
    delete ctx;
}
const char* ftdi_get_error_string(ftdi_context*) { return "injected error"; }
int ftdi_set_interface(ftdi_context*, ftdi_interface interface) {
    fake.interface = interface;
    return fake.failure == "interface" ? -1 : 0;
}
int ftdi_usb_open_dev(ftdi_context* ctx, libusb_device* device) {
    ++fake.opens;
    fake.openedDevice = device;
    CHECK(ctx->module_detach_mode == AUTO_DETACH_REATACH_SIO_MODULE);
    if (fake.openStatus < 0) return fake.openStatus;
    ctx->usb_dev = new libusb_device_handle{device};
    ++fake.handles;
    switch (device->version) {
        case 0x0700: ctx->type = TYPE_2232H; break;
        case 0x0800: ctx->type = TYPE_4232H; break;
        case 0x0900: ctx->type = TYPE_232H; break;
        default: ctx->type = TYPE_2232C; break;
    }
    return 0;
}
int ftdi_usb_close(ftdi_context* ctx) {
    ++fake.closes;
    delete ctx->usb_dev;
    ctx->usb_dev = nullptr;
    --fake.handles;
    return 0;
}
int ftdi_tcioflush(ftdi_context*) { fake.replies.clear(); return fake.failure == "flush" ? -1 : 0; }
int ftdi_set_latency_timer(ftdi_context*, unsigned char) { return 0; }
int ftdi_write_data_set_chunksize(ftdi_context*, unsigned int) { return 0; }
int ftdi_set_bitmode(ftdi_context*, unsigned char, unsigned char mode) {
    if (mode == BITMODE_RESET) ++fake.resets;
    return (fake.failure == "mode" || fake.restartFails) && mode == BITMODE_MPSSE ? -1 : 0;
}
int ftdi_write_data(ftdi_context*, const unsigned char* bytes, int size) {
    fake.writes.emplace_back(bytes, bytes + size);
    fake.interpret(fake.writes.back());
    if (fake.failure == "bad sync") std::fill(fake.replies.begin(), fake.replies.end(), uint8_t{0});
    if (fake.failure == "sync timeout") fake.replies.clear();
    return size;
}
ftdi_transfer_control* ftdi_write_data_submit(ftdi_context*, unsigned char* bytes, int size) {
    fake.calls.push_back('S');
    fake.submitted.emplace_back(bytes, bytes + size);
    if (fake.failure == "submit") return nullptr;
    fake.interpret(fake.submitted.back());
    if (fake.failure == "timeout") fake.replies.clear();
    ++fake.pending;
    auto* control = new ftdi_transfer_control{};
    control->size = size;
    return control;
}
int ftdi_transfer_data_done(ftdi_transfer_control* control) {
    fake.calls.push_back('D');
    const int size = control->size;
    delete control;
    --fake.pending;
    if (fake.failure == "done") return -1;
    return fake.failure == "short" ? size - 1 : size;
}
void ftdi_transfer_data_cancel(ftdi_transfer_control* control, timeval*) {
    fake.calls.push_back('C');
    delete control;
    --fake.pending;
}
int ftdi_read_data(ftdi_context* ctx, unsigned char* bytes, int size) {
    CHECK(size > 0);
    CHECK(ctx->usb_read_timeout > 0);
    CHECK(ctx->usb_read_timeout <= 1000);
    if (fake.pending) fake.calls.push_back('R');
    if (fake.idleReads) { --fake.idleReads; return 0; }
    if (fake.replies.empty()) return LIBUSB_ERROR_TIMEOUT;
    const int count = std::min({size, fake.maxRead, static_cast<int>(fake.replies.size())});
    std::copy_n(fake.replies.begin(), count, bytes);
    fake.replies.erase(fake.replies.begin(), fake.replies.begin() + count);
    return count;
}
ssize_t libusb_get_device_list(libusb_context*, libusb_device*** list) {
    if (fake.failure == "list") return LIBUSB_ERROR_IO;
    *list = new libusb_device*[fake.devices.size() + 1]{};
    for (std::size_t i = 0; i < fake.devices.size(); ++i) (*list)[i] = &fake.devices[i];
    ++fake.lists;
    return static_cast<ssize_t>(fake.devices.size());
}
void libusb_free_device_list(libusb_device** list, int unref) {
    CHECK(unref == 1);
    delete[] list;
    --fake.lists;
}
int libusb_get_device_descriptor(libusb_device* device, libusb_device_descriptor* desc) {
    desc->idVendor = 0x0403;
    desc->idProduct = device->product;
    desc->bcdDevice = device->version;
    desc->iSerialNumber = 1;
    desc->iProduct = 2;
    return 0;
}
int libusb_open(libusb_device* device, libusb_device_handle** handle) {
    if (fake.failure == "descriptor open" || !device->accessible) return LIBUSB_ERROR_ACCESS;
    *handle = new libusb_device_handle{device};
    ++fake.handles;
    return 0;
}
uint8_t libusb_get_bus_number(libusb_device*) { return 1; }
uint8_t libusb_get_device_address(libusb_device* device) {
    return static_cast<uint8_t>(device - fake.devices.data() + 2);
}
void libusb_close(libusb_device_handle* handle) { delete handle; --fake.handles; }
int libusb_get_string_descriptor_ascii(libusb_device_handle* handle, uint8_t index,
                                       unsigned char* data, int length) {
    if (fake.failure == "string") return LIBUSB_ERROR_IO;
    const std::string value = index == 1 ? handle->device->serial : "MStar programmer";
    REQUIRE(static_cast<int>(value.size()) < length);
    std::copy(value.begin(), value.end(), data);
    return static_cast<int>(value.size());
}
const char* libusb_error_name(int) { return "injected USB error"; }
}

TEST_CASE_METHOD(Fixture, "Linux enumeration exposes only MPSSE channels without claiming USB", "[linux]") {
    fake.devices.push_back({0x6001, 0x0600, "UART"});
    auto devices = FtdiI2c::enumerate();
    REQUIRE(devices);
    REQUIRE(devices->size() == 1);
    CHECK(devices->front().serial == "MSTARA");
    CHECK(devices->front().location == "A");
    CHECK(devices->front().kind == "FT2232C/D");
    CHECK_FALSE(devices->front().comPort);
    CHECK(devices->front().usbLocation == "1:2");
    CHECK(devices->front().accessError.empty());
    CHECK(fake.opens == 0);
    CHECK(fake.writes.empty());
}

TEST_CASE_METHOD(Fixture, "Linux lists inaccessible flashers alongside accessible ones", "[linux]") {
    fake.devices[0].accessible = false;
    fake.devices.push_back({0x6014, 0x0900, "SECOND"});
    auto devices = FtdiI2c::enumerate();
    REQUIRE(devices);
    REQUIRE(devices->size() == 2);
    CHECK(devices->at(0).kind == "FT2232C/D");
    CHECK(devices->at(0).location == "A");
    CHECK(devices->at(0).usbLocation == "1:2");
    CHECK(devices->at(0).serial.empty());
    CHECK(devices->at(0).description.empty());
    CHECK(devices->at(0).accessError.find("permissions/udev") != std::string::npos);
    CHECK(devices->at(1).kind == "FT232H");
    CHECK(devices->at(1).serial == "SECOND");
    CHECK(devices->at(1).usbLocation == "1:3");
    CHECK(devices->at(1).accessError.empty());
    CHECK(fake.opens == 0);
    CHECK(fake.writes.empty());
}

TEST_CASE_METHOD(Fixture, "Linux listing handles empty inventories and unavailable strings", "[linux]") {
    SECTION("no devices") {
        fake.devices.clear();
        auto devices = FtdiI2c::enumerate();
        REQUIRE(devices);
        CHECK(devices->empty());
    }
    SECTION("strings unreadable") {
        fake.failure = "string";
        auto devices = FtdiI2c::enumerate();
        REQUIRE(devices);
        REQUIRE(devices->size() == 1);
        CHECK(devices->front().serial.empty());
        CHECK_FALSE(devices->front().accessError.empty());
    }
    SECTION("enumeration failure") {
        fake.failure = "list";
        CHECK_FALSE(FtdiI2c::enumerate());
    }
    CHECK(fake.opens == 0);
    CHECK(fake.writes.empty());
}

TEST_CASE_METHOD(Fixture, "Linux selects the retained device and rejects ambiguity", "[linux]") {
    fake.devices.push_back({0x6010, 0x0500, "SECOND"});
    SECTION("ambiguous") {
        auto result = FtdiI2c::open({});
        REQUIRE_FALSE(result);
        CHECK(result.error().code == ErrorCode::InvalidArgument);
        CHECK(fake.opens == 0);
    }
    SECTION("selector") {
        ProgrammerSelector selector;
        selector.serial = "SECONDA";
        selector.location = "A";
        auto result = FtdiI2c::open(selector);
        REQUIRE(result);
        CHECK(fake.openedDevice == &fake.devices[1]);
        CHECK(fake.interface == INTERFACE_A);
    }
    SECTION("first discovered") {
        ProgrammerSelector selector;
        selector.firstMatch = true;
        auto result = FtdiI2c::open(selector);
        REQUIRE(result);
        CHECK(fake.openedDevice == &fake.devices[0]);
        CHECK(fake.interface == INTERFACE_A);
    }
    SECTION("no match") {
        ProgrammerSelector selector;
        selector.location = "B"; // FT2232D channel B is UART only.
        auto result = FtdiI2c::open(selector);
        REQUIRE_FALSE(result);
        CHECK(result.error().code == ErrorCode::DeviceNotFound);
        CHECK(fake.opens == 0);
    }
}

TEST_CASE_METHOD(Fixture, "Linux FT2232D setup uses no H-series MPSSE commands", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    CHECK(fake.writes == std::vector<std::vector<uint8_t>>{
        {0xAA, 0x87}, {0xAB, 0x87}, {0x85, 0x80, 3, 0x10}, {0x86, 59, 0}});
    REQUIRE(device->setClock(400000));
    CHECK(fake.writes.back() == std::vector<uint8_t>{0x86, 14, 0});
    const auto count = fake.writes.size();
    CHECK_FALSE(device->setClock(0));
    CHECK_FALSE(device->setClock(91));
    CHECK_FALSE(device->setClock(6000001));
    CHECK(fake.writes.size() == count);
}

TEST_CASE_METHOD(Fixture, "Linux H-series channel selection and clock base", "[linux]") {
    fake.devices = {{0x6010, 0x0700, "HIGH"}};
    ProgrammerSelector selector;
    selector.serial = "HIGHB";
    auto device = FtdiI2c::open(selector);
    REQUIRE(device);
    CHECK(fake.interface == INTERFACE_B);
    CHECK(fake.writes[2] == std::vector<uint8_t>{0x8B, 0x8D, 0x97});
}

TEST_CASE_METHOD(Fixture, "Linux combined reads are one USB write with a repeated START", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    fake.ackScript = {0xFE, 0, 0}; // upper ACK bits are irrelevant
    fake.readData = {0xEF, 0xAA};
    fake.idleReads = 2; // libftdi may first return only modem-status data
    const std::array<uint8_t, 1> tx{0x11};
    std::array<uint8_t, 2> rx{};
    REQUIRE(device->writeRead(0x49, tx, rx));
    CHECK(rx == std::array<uint8_t, 2>{0xEF, 0xAA});
    CHECK(fake.events == std::vector<char>{'S', 'W', 'W', 'S', 'W', 'R', 'R', 'P'});
    CHECK(fake.masterNacks == std::vector<bool>{false, true});
    CHECK(fake.submitted.size() == 1);
    CHECK(fake.submitted.front().back() == 0x87);
    CHECK(fake.writes.empty());
}

TEST_CASE_METHOD(Fixture, "Linux sends a whole SPI transaction as one USB write and one read", "[linux][isp]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    MstarIsp isp(*device, 0x49);
    std::vector<uint8_t> page(2176);
    for (std::size_t i = 0; i < page.size(); ++i) page[i] = static_cast<uint8_t>(i * 37);
    fake.readData.assign(page.begin(), page.end());
    const std::array<uint8_t, 4> command{0x03, 0, 0, 0};
    std::vector<uint8_t> rx(page.size());
    REQUIRE(isp.transaction(command, rx));
    CHECK(rx == page);
    CHECK(fake.transactions == Transactions{{0x92, 0x10, 0x03, 0, 0, 0}, {0x92, 0x11}, {0x93}, {0x92, 0x12}});
    CHECK(fake.stops == 3);
    CHECK(fake.submitted.size() == 1);
    CHECK(fake.writes.empty());
    CHECK(fake.calls == std::vector<char>{'S', 'R', 'D'});
}

TEST_CASE_METHOD(Fixture, "Linux collects replies while a large write is still pending", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    fake.maxRead = 62; // one full-speed packet at a time
    REQUIRE(device->write(0x49, std::vector<uint8_t>(2052, 0xA5)));
    CHECK(fake.transmitted.size() == 2053);
    CHECK(fake.submitted.size() == 1);
    REQUIRE(fake.calls.size() > 3);
    CHECK(fake.calls.front() == 'S');
    CHECK(fake.calls[1] == 'R');
    CHECK(fake.calls.back() == 'D');
    CHECK(fake.replies.empty());
}

TEST_CASE_METHOD(Fixture, "Linux reports NACKs from a queued call and stays usable", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    std::string expected;
    // Settling before the sample is what makes these visible at all.
    SECTION("address") { fake.ackScript = {1}; expected = "address 0x49 was NACKed"; }
    SECTION("data") { fake.ackScript = {0, 0, 1}; expected = "data byte 1 (0x02)"; }
    auto result = device->write(0x49, std::array<uint8_t, 3>{1, 2, 3});
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::I2cNack);
    CHECK(result.error().message.find(expected) != std::string::npos);
    CHECK(fake.transmitted.size() == 4); // already queued: every byte was clocked
    CHECK(fake.stops == 1);
    CHECK(fake.resets == 0);
    CHECK(fake.replies.empty());
    REQUIRE(device->write(0x49, {}));
}

TEST_CASE_METHOD(Fixture, "Linux attributes queued NACKs to the SPI body or to SPI_END", "[linux][isp]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    MstarIsp isp(*device, 0x49);
    fake.readData = {0x11};
    std::array<uint8_t, 1> rx{};
    const std::array<uint8_t, 1> command{0x9F};
    // ACK slots: 92 10 9F | 92 11 93 | 92 12
    std::string expected;
    std::size_t submissions = 1; // SPI_END is queued with the body
    SECTION("body") { fake.ackScript = {0, 0, 1}; expected = "I2C write to 0x49 was NACKed at data byte 1 (0x9f)"; }
    SECTION("SPI_END") {
        fake.ackScript = {0, 0, 0, 0, 0, 0, 1};
        expected = "SPI_END failed: I2C write address 0x49 was NACKed";
        submissions = 2; // refused, so offered once more on its own
    }
    auto result = isp.transaction(command, rx);
    REQUIRE_FALSE(result);
    CHECK(result.error().message == expected);
    CHECK(fake.transactions.back() == std::vector<uint8_t>{0x92, 0x12});
    CHECK(fake.submitted.size() == submissions);
}

TEST_CASE_METHOD(Fixture, "Linux USB failures resynchronize, release the bus and never replay", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    ErrorCode expected = ErrorCode::I2cTransfer;
    SECTION("timeout") { fake.failure = "timeout"; expected = ErrorCode::Timeout; }
    SECTION("short write") { fake.failure = "short"; }
    SECTION("write failure") { fake.failure = "done"; expected = ErrorCode::Ftdi; }
    SECTION("submit failure") { fake.failure = "submit"; expected = ErrorCode::Ftdi; }
    const std::array<uint8_t, 1> tx{0x11};
    std::array<uint8_t, 1> rx{};
    fake.readData = {0x5A};
    auto result = device->writeRead(0x49, tx, rx);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == expected);
    CHECK(result.error().message.find("unusable") == std::string::npos);
    CHECK(fake.submitted.size() == 1);
    CHECK(fake.resets == 1);
    CHECK(fake.writes.back() == stop());
    // Stale replies were flushed and the engine resynchronized.
    fake.failure.clear();
    fake.readData = {0x5A};
    REQUIRE(device->writeRead(0x49, tx, rx));
    CHECK(rx[0] == 0x5A);
}

TEST_CASE_METHOD(Fixture, "Linux sends SPI_END once more after a USB failure", "[linux][isp]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    MstarIsp isp(*device, 0x49);
    fake.failure = "short"; // every submitted write stays short
    const std::array<uint8_t, 1> command{0x06};
    auto result = isp.transaction(command, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("SPI_END also failed") != std::string::npos);
    CHECK(fake.submitted.size() == 2); // the transaction, then SPI_END alone
    CHECK(fake.transactions.back() == std::vector<uint8_t>{0x92, 0x12});
}

TEST_CASE_METHOD(Fixture, "Linux refuses further transfers when it cannot resynchronize", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    fake.failure = "timeout";
    fake.restartFails = true;
    auto first = device->write(0x49, {});
    REQUIRE_FALSE(first);
    CHECK(first.error().code == ErrorCode::Timeout); // the primary failure is kept
    CHECK(first.error().message.find("unusable") != std::string::npos);
    const auto submits = fake.submitted.size();
    CHECK_FALSE(device->write(0x49, {}));
    CHECK_FALSE(device->setClock(100000));
    CHECK(fake.submitted.size() == submits);
}

TEST_CASE_METHOD(Fixture, "Linux standalone reads and address-only writes", "[linux]") {
    auto device = FtdiI2c::open({});
    REQUIRE(device);
    fake.quiet();
    REQUIRE(device->write(0x49, {}));
    CHECK(fake.transactions == Transactions{{0x92}});
    fake.readData = {0xA5};
    std::array<uint8_t, 1> rx{};
    REQUIRE(device->read(0x49, rx));
    CHECK(rx[0] == 0xA5);
    CHECK(fake.transactions.back() == std::vector<uint8_t>{0x93});
    CHECK(fake.stops == 2);
    const auto count = fake.submitted.size();
    CHECK_FALSE(device->read(0x49, {}));
    CHECK_FALSE(device->write(0x80, {}));
    CHECK(fake.submitted.size() == count);
}

TEST_CASE_METHOD(Fixture, "Linux initialization failures release all resources exactly once", "[linux]") {
    int closes = 0;
    SECTION("allocation") { fake.failure = "new"; }
    SECTION("USB list") { fake.failure = "list"; }
    SECTION("permissions") { fake.failure = "descriptor open"; }
    SECTION("descriptor string") { fake.failure = "string"; }
    SECTION("interface") { fake.failure = "interface"; }
    SECTION("busy") { fake.openStatus = -5; }
    SECTION("flush") { fake.failure = "flush"; closes = 1; }
    SECTION("MPSSE mode") { fake.failure = "mode"; closes = 1; }
    SECTION("synchronization") { fake.failure = "bad sync"; closes = 1; }
    SECTION("synchronization timeout") { fake.failure = "sync timeout"; closes = 1; }
    auto result = FtdiI2c::open({});
    REQUIRE_FALSE(result);
    if (fake.openStatus == -5) CHECK(result.error().code == ErrorCode::DeviceBusy);
    CHECK(fake.closes == closes);
}
