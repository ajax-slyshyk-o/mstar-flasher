#include "mstar/transport/ftdi/ftdi_i2c.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include <ftdi.h>
#include <libusb.h>
#include <fmt/format.h>

#include "../mpsse.hpp"

namespace mstar::ftdi {
namespace {
auto fail(ErrorCode code, std::string message) {
    return std::unexpected(Error{code, std::move(message)});
}

auto usbError(int status, const char* operation) {
    return fail(ErrorCode::Usb, fmt::format("{}: {}; check USB permissions/udev and connection",
                                          operation, libusb_error_name(status)));
}

// Retain the inventory until open completes: a second enumeration could reorder devices.
struct Inventory {
    libusb_device** devices = nullptr;
    struct Channel {
        ProgrammerInfo info;
        libusb_device* device;
        ftdi_interface interface;
        ftdi_chip_type type;
    };
    std::vector<Channel> channels;
    ~Inventory() { if (devices) libusb_free_device_list(devices, 1); }

    Result<void> scan(ftdi_context* ctx, bool allowUnavailable = false) {
        if (!ctx) return fail(ErrorCode::Usb, "ftdi_new failed");
        const auto count = libusb_get_device_list(ctx->usb_ctx, &devices);
        if (count < 0) return usbError(static_cast<int>(count), "USB enumeration failed");
        for (std::ptrdiff_t i = 0; i < count; ++i) {
            libusb_device_descriptor desc{};
            if (const int r = libusb_get_device_descriptor(devices[i], &desc); r < 0)
                return usbError(r, "USB descriptor failed");
            if (desc.idVendor != 0x0403) continue;
            const char* kind = nullptr;
            ftdi_chip_type type = TYPE_2232C;
            int ports = 1;
            // Standard FTDI IDs and chip revisions; only MPSSE-capable channels.
            if (desc.idProduct == 0x6010 && desc.bcdDevice == 0x0500) {
                kind = "FT2232C/D";
            } else if (desc.idProduct == 0x6010 && desc.bcdDevice == 0x0700) {
                kind = "FT2232H"; type = TYPE_2232H; ports = 2;
            } else if (desc.idProduct == 0x6011 && desc.bcdDevice == 0x0800) {
                kind = "FT4232H"; type = TYPE_4232H; ports = 2;
            } else if (desc.idProduct == 0x6014 && desc.bcdDevice == 0x0900) {
                kind = "FT232H"; type = TYPE_232H;
            } else {
                continue;
            }
            // Reading descriptors claims no interface and leaves the UART driver attached.
            libusb_device_handle* raw = nullptr;
            const int opened = libusb_open(devices[i], &raw);
            if (opened < 0 && !allowUnavailable)
                return usbError(opened, "USB descriptor open failed");
            std::unique_ptr<libusb_device_handle, decltype(&libusb_close)> handle(raw, libusb_close);
            const auto string = [&](uint8_t index) -> Result<std::string> {
                if (opened < 0) return usbError(opened, "USB descriptor open failed");
                if (index == 0) return std::string{};
                std::array<unsigned char, 256> buffer{};
                const int size = libusb_get_string_descriptor_ascii(raw, index, buffer.data(),
                                                                    static_cast<int>(buffer.size()));
                if (size < 0) return usbError(size, "USB string failed");
                return std::string(reinterpret_cast<char*>(buffer.data()), size);
            };
            auto serial = string(desc.iSerialNumber);
            if (!serial && !allowUnavailable) return std::unexpected(serial.error());
            auto description = string(desc.iProduct);
            if (!description && !allowUnavailable) return std::unexpected(description.error());
            const std::string accessError = !serial ? serial.error().message :
                                            !description ? description.error().message : "";
            const auto usbLocation = fmt::format("{}:{}", libusb_get_bus_number(devices[i]),
                                                libusb_get_device_address(devices[i]));
            for (int port = 0; port < ports; ++port) {
                std::string letter(1, static_cast<char>('A' + port));
                // Match D2XX's per-channel serials on multi-interface chips.
                channels.push_back({ProgrammerInfo{
                    .kind = kind,
                    .description = description && !description->empty() ?
                        *description + (type == TYPE_232H ? "" : " " + letter) : "",
                    .serial = serial && !serial->empty() ?
                        *serial + (type == TYPE_232H ? "" : letter) : "",
                    .location = letter,
                    .inUse = false, // libusb reports busy only when claiming the interface
                    .comPort = std::nullopt,
                    .usbLocation = usbLocation,
                    .accessError = accessError,
                }, devices[i], port == 0 ? INTERFACE_A : INTERFACE_B, type});
            }
        }
        return {};
    }
};

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
// libusb splits this further; large enough that a page needs few resubmissions.
constexpr unsigned kWriteChunkBytes = 32768;

// I2cMessage plus the case of a plain read, which has no write phase.
struct Message {
    std::span<const uint8_t> tx;
    std::span<uint8_t> rx;
    bool writes = true;
};

// The MPSSE stream for a list of messages and the replies it will produce:
// one byte per ACK slot and one per byte read, in queue order.
struct Batch {
    std::vector<uint8_t> command;
    std::size_t replies = 0;

    void writeByte(uint8_t value) { mpsse::appendWriteByte(command, value); ++replies; }

    void append(uint8_t address, const Message& message) {
        if (message.writes) {
            mpsse::appendStart(command);
            writeByte(static_cast<uint8_t>(address << 1));
            for (const auto byte : message.tx) writeByte(byte);
        }
        if (!message.rx.empty()) {
            mpsse::appendStart(command);
            writeByte(static_cast<uint8_t>((address << 1) | 1));
            // The slave now takes over SDA for the first data bit; no USB round
            // trip separates it from the ACK any more, so hold here.
            mpsse::gpio(command, 0, 0x11, mpsse::kSettleGpioWrites);
            for (std::size_t i = 0; i < message.rx.size(); ++i)
                mpsse::appendReadByte(command, i + 1 == message.rx.size());
            replies += message.rx.size();
        }
        mpsse::appendStop(command);
    }
};

// Consumes one message's replies, in the order Batch::append queued them, and
// reports its first NACK. Read data is copied out only if every ACK was good.
Result<void> parse(std::span<const uint8_t>& replies, uint8_t address, const Message& message) {
    Result<void> result;
    const auto ack = [&](bool reading, std::size_t dataByte, bool isAddress) {
        const bool nack = replies.front() & 1; // upper bits are older samples
        replies = replies.subspan(1);
        if (!nack || !result) return;
        result = fail(ErrorCode::I2cNack, isAddress
            ? fmt::format("I2C {} address {:#04x} was NACKed", reading ? "read" : "write", address)
            : fmt::format("I2C write to {:#04x} was NACKed at data byte {} ({:#04x})",
                          address, dataByte, message.tx[dataByte]));
    };
    if (message.writes) {
        ack(false, 0, true);
        for (std::size_t i = 0; i < message.tx.size(); ++i) ack(false, i, false);
    }
    if (!message.rx.empty()) {
        ack(true, 0, true);
        if (result) std::copy_n(replies.begin(), message.rx.size(), message.rx.begin());
        replies = replies.subspan(message.rx.size());
    }
    return result;
}
} // namespace

struct FtdiI2c::Impl {
    std::unique_ptr<ftdi_context, decltype(&ftdi_free)> ctx{ftdi_new(), ftdi_free};
    uint32_t clockHz = 100000;
    bool usable = false;
    ~Impl() { if (ctx && ctx->usb_dev) ftdi_usb_close(ctx.get()); }

    Result<void> check(int status, const char* operation) {
        if (status >= 0) return {};
        return fail(ErrorCode::Ftdi, fmt::format("{} failed ({}): {}", operation, status,
                                               ftdi_get_error_string(ctx.get())));
    }

    Result<void> ready() const {
        if (!usable)
            return fail(ErrorCode::I2cTransfer,
                "FTDI channel is unusable after an I/O or initialization failure; close and reopen it");
        return {};
    }

    Result<void> send(std::span<const uint8_t> bytes) {
        const int sent = ftdi_write_data(ctx.get(), bytes.data(), static_cast<int>(bytes.size()));
        if (auto r = check(sent, "ftdi_write_data"); !r) return r;
        if (static_cast<std::size_t>(sent) != bytes.size())
            return fail(ErrorCode::I2cTransfer, "Short FTDI write; commands were not retried");
        return {};
    }

    // One deadline for the whole reply, even when USB returns only status bytes
    // or partial data.
    Result<void> receive(std::span<uint8_t> bytes, milliseconds limit = milliseconds(1000)) {
        const auto deadline = Clock::now() + limit;
        std::size_t received = 0;
        while (received < bytes.size()) {
            const auto remaining = std::chrono::ceil<milliseconds>(deadline - Clock::now());
            if (remaining.count() <= 0) return fail(ErrorCode::Timeout, "FTDI read timed out");
            ctx->usb_read_timeout = static_cast<int>(std::min<int64_t>(remaining.count(), 1000));
            const auto wanted = bytes.size() - received;
            const int count = ftdi_read_data(ctx.get(), bytes.data() + received, static_cast<int>(wanted));
            if (count == LIBUSB_ERROR_TIMEOUT) return fail(ErrorCode::Timeout, "FTDI read timed out");
            if (auto r = check(count, "ftdi_read_data"); !r) return r;
            if (static_cast<std::size_t>(count) > wanted)
                return fail(ErrorCode::I2cTransfer, "Oversized FTDI read");
            received += static_cast<std::size_t>(count);
        }
        return {};
    }

    Result<void> writeDivisor(uint32_t hz) {
        // Two-phase 12 MHz MPSSE: SCL = 6 MHz / (divisor + 1).
        // Round up the divisor so the selected clock never exceeds the request.
        const uint32_t divisor = (6000000u + hz - 1) / hz - 1;
        const std::array<uint8_t, 3> command{0x86, static_cast<uint8_t>(divisor),
                                           static_cast<uint8_t>(divisor >> 8)};
        if (auto r = send(command); !r) return r;
        clockHz = hz;
        return {};
    }

    Result<void> setClock(uint32_t hz) {
        if (hz < 92 || hz > 6000000)
            return fail(ErrorCode::InvalidArgument, "I2C clock must be in 92..6000000 Hz");
        if (auto r = ready(); !r) return r;
        return writeDivisor(hz);
    }

    // Restart MPSSE with empty buffers and prove that replies are aligned.
    Result<void> startEngine() {
        if (auto r = check(ftdi_set_bitmode(ctx.get(), 0, BITMODE_RESET), "MPSSE reset"); !r) return r;
        if (auto r = check(ftdi_tcioflush(ctx.get()), "ftdi_tcioflush"); !r) return r;
        if (auto r = check(ftdi_set_bitmode(ctx.get(), 0, BITMODE_MPSSE), "MPSSE enable"); !r) return r;
        for (uint8_t invalid : {uint8_t{0xAA}, uint8_t{0xAB}}) {
            const std::array<uint8_t, 2> command{invalid, 0x87};
            if (auto r = send(command); !r) return r;
            std::array<uint8_t, 2> reply{};
            if (auto r = receive(reply); !r) return r;
            if (reply != std::array<uint8_t, 2>{0xFA, invalid})
                return fail(ErrorCode::Ftdi, "MPSSE synchronization response does not match");
        }
        if (ctx->type != TYPE_2232C) {
            // H-series: use the same 12 MHz base and two-phase clocking as FT2232D.
            constexpr std::array<uint8_t, 3> mode{0x8B, 0x8D, 0x97};
            if (auto r = send(mode); !r) return r;
        }
        constexpr std::array<uint8_t, 4> idle{0x85, 0x80, 3, 0x10}; // loopback off, release bus
        if (auto r = send(idle); !r) return r;
        return writeDivisor(clockHz);
    }

    Result<void> initialize(const Inventory::Channel& channel) {
        ctx->module_detach_mode = AUTO_DETACH_REATACH_SIO_MODULE;
        ctx->usb_read_timeout = 1000;
        ctx->usb_write_timeout = 1000;
        if (auto r = check(ftdi_set_interface(ctx.get(), channel.interface), "ftdi_set_interface"); !r)
            return r;
        const int opened = ftdi_usb_open_dev(ctx.get(), channel.device);
        if (opened < 0)
            return fail(opened == -5 ? ErrorCode::DeviceBusy : ErrorCode::Usb,
                        fmt::format("ftdi_usb_open_dev failed ({}): {}; check USB permissions/udev "
                                    "and other programs using the adapter", opened,
                                    ftdi_get_error_string(ctx.get())));
        if (ctx->type != channel.type) return fail(ErrorCode::Ftdi, "Unexpected FTDI chip type");
        if (auto r = check(ftdi_set_latency_timer(ctx.get(), 1), "ftdi_set_latency_timer"); !r) return r;
        if (auto r = check(ftdi_write_data_set_chunksize(ctx.get(), kWriteChunkBytes),
                           "ftdi_write_data_set_chunksize"); !r) return r;
        if (auto r = startEngine(); !r) return r;
        usable = true;
        return {};
    }

    // One logical USB write and one read. The read is serviced while the write is
    // still in flight: the FT2232D buffers only a few hundred reply bytes, and
    // MPSSE stops consuming commands until somebody collects them.
    Result<void> exchange(std::vector<uint8_t>& command, std::span<uint8_t> reply) {
        command.push_back(mpsse::kSendImmediate);
        // Allow twice the wire time (9 clocks per reply byte) and a slow USB path.
        const milliseconds limit(1000 + reply.size() * 18000 / clockHz + command.size() / 200);
        const int size = static_cast<int>(command.size());
        auto* writing = ftdi_write_data_submit(ctx.get(), command.data(), size);
        if (!writing)
            return recover(Error{ErrorCode::Ftdi, fmt::format("ftdi_write_data_submit failed: {}",
                                                            ftdi_get_error_string(ctx.get()))});
        if (auto r = receive(reply, limit); !r) {
            timeval wait{1, 0};
            ftdi_transfer_data_cancel(writing, &wait);
            return recover(r.error());
        }
        const int sent = ftdi_transfer_data_done(writing);
        if (sent < 0)
            return recover(Error{ErrorCode::Ftdi, fmt::format("FTDI write failed: {}",
                                                            ftdi_get_error_string(ctx.get()))});
        if (sent != size)
            return recover(Error{ErrorCode::I2cTransfer, "Short FTDI write; commands were not retried"});
        return {};
    }

    // A stream may have been cut off inside an instruction, and late replies must
    // never be read as a later call's ACKs. Restart the engine, then release the
    // bus; refuse further use if that cannot be proven to work. Never replays.
    std::unexpected<Error> recover(Error error) {
        usable = false;
        std::vector<uint8_t> stop;
        mpsse::appendStop(stop);
        if (!startEngine() || !send(stop))
            error.message += "; FTDI channel unusable; close and reopen it";
        else
            usable = true;
        return std::unexpected(std::move(error));
    }

    // Queues all messages in one exchange. The return value is the USB transfer
    // itself; outcomes[i] is message i's ACK check, valid only if that succeeded.
    Result<void> perform(uint8_t address, std::span<const Message> messages,
                         std::span<Result<void>> outcomes) {
        if (address > 0x7F) return fail(ErrorCode::InvalidArgument, "I2C address must be 7-bit");
        if (auto r = ready(); !r) return r;
        Batch batch;
        for (const auto& message : messages) batch.append(address, message);
        std::vector<uint8_t> replies(batch.replies);
        if (auto r = exchange(batch.command, replies); !r) return r;
        std::span<const uint8_t> remaining(replies);
        for (std::size_t i = 0; i < messages.size(); ++i)
            outcomes[i] = parse(remaining, address, messages[i]);
        return {};
    }

    Result<void> single(uint8_t address, const Message& message) {
        Result<void> outcome;
        if (auto r = perform(address, {&message, 1}, {&outcome, 1}); !r) return r;
        return outcome;
    }
};

FtdiI2c::FtdiI2c(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
FtdiI2c::FtdiI2c(FtdiI2c&&) noexcept = default;
FtdiI2c& FtdiI2c::operator=(FtdiI2c&&) noexcept = default;
FtdiI2c::~FtdiI2c() = default;

Result<std::vector<ProgrammerInfo>> FtdiI2c::enumerate() {
    Impl impl;
    Inventory inventory;
    if (auto r = inventory.scan(impl.ctx.get(), true); !r) return std::unexpected(r.error());
    std::vector<ProgrammerInfo> info;
    for (auto& channel : inventory.channels) info.push_back(std::move(channel.info));
    return info;
}

Result<FtdiI2c> FtdiI2c::open(const ProgrammerSelector& selector) {
    auto impl = std::make_unique<Impl>();
    Inventory inventory;
    if (auto r = inventory.scan(impl->ctx.get()); !r) return std::unexpected(r.error());
    const Inventory::Channel* selected = nullptr;
    for (const auto& channel : inventory.channels) {
        const auto& info = channel.info;
        if (selector.serial && *selector.serial != info.serial) continue;
        if (selector.description && *selector.description != info.description) continue;
        if (selector.location && *selector.location != info.location) continue;
        if (selected) return fail(ErrorCode::InvalidArgument,
                                  "Multiple FTDI channels match; narrow the selection with --serial");
        selected = &channel;
        if (selector.firstMatch) break;
    }
    if (!selected) return fail(ErrorCode::DeviceNotFound, "No matching MPSSE-capable FTDI channel found");
    if (auto r = impl->initialize(*selected); !r) return std::unexpected(r.error());
    return FtdiI2c(std::move(impl));
}

Result<void> FtdiI2c::setClock(uint32_t hz) { return impl_->setClock(hz); }
Result<void> FtdiI2c::write(uint8_t address, std::span<const uint8_t> data) {
    return impl_->single(address, {data, {}});
}
Result<void> FtdiI2c::read(uint8_t address, std::span<uint8_t> data) {
    if (data.empty()) return fail(ErrorCode::InvalidArgument, "I2C read needs a nonempty buffer");
    return impl_->single(address, {{}, data, false});
}
Result<void> FtdiI2c::writeRead(uint8_t address, std::span<const uint8_t> tx, std::span<uint8_t> rx) {
    if (rx.empty()) return fail(ErrorCode::InvalidArgument, "I2C writeRead needs a nonempty read buffer");
    return impl_->single(address, {tx, rx});
}
I2cTransferResult FtdiI2c::transfer(
    uint8_t address, std::span<const I2cMessage> body, std::span<const uint8_t> release
) {
    std::vector<Message> messages;
    for (const auto& message : body) messages.push_back({message.tx, message.rx});
    messages.push_back({release, {}});
    std::vector<Result<void>> outcomes(messages.size());
    if (auto r = impl_->perform(address, messages, outcomes); !r) {
        // The queued release may not have run; attempt it once on the recovered
        // engine. Sending it twice is harmless: SPI chip-select is just released.
        return {r, write(address, release)};
    }
    I2cTransferResult result{{}, outcomes.back()};
    for (std::size_t i = 0; i < body.size() && result.body; ++i) result.body = outcomes[i];
    return result;
}
} // namespace mstar::ftdi
