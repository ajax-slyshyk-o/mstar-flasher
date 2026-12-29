#include "mstar/isp/mstar_isp.hpp"

#include <array>
#include <chrono>
#include <thread>
#include <vector>

namespace mstar {

namespace {
constexpr std::array<uint8_t, 5> kActivationString{'M', 'S', 'T', 'A', 'R'};
constexpr uint8_t kStatusIdle = 0xC0;
constexpr uint8_t kStatusSpiOpen = 0x80; // "communication ongoing"
constexpr int kReleaseAttempts = 10;
constexpr std::chrono::milliseconds kReleasePause{10};
} // namespace

MstarIsp::MstarIsp(I2cMaster& i2c, uint8_t ispAddress)
    : i2c_(&i2c), ispAddress_(ispAddress) {}

Result<void> MstarIsp::unlockDebugPort() {
    // Sequence taken from microsnander's sigmastar.c (debug_port_to_isp), with
    // its register-read check: the UART-mode register must read back zero.
    static constexpr std::array<uint8_t, 5> kSerdb{'S', 'E', 'R', 'D', 'B'};
    static constexpr std::array<uint8_t, 7> kInit{0x81, 0x83, 0x84, 0x53, 0x7F, 0x35, 0x71};
    static constexpr std::array<uint8_t, 7> kUart{0x10, 0x00, 0x00, 0x0E, 0x12, 0x00, 0x00};
    static constexpr std::array<uint8_t, 2> kLeave{0x34, 0x45};
    constexpr uint8_t address = kDebugPortAddress;

    if (auto r = i2c_->write(address, kSerdb); !r) return r;
    for (uint8_t byte : kInit) {
        const std::array<uint8_t, 1> single{byte};
        if (auto r = i2c_->write(address, single); !r) return r;
    }
    if (auto r = i2c_->write(address, kUart); !r) return r;
    if (auto r = i2c_->write(address, std::span(kUart).first(6)); !r) return r;
    std::array<uint8_t, 1> reg{0xFF};
    if (auto r = i2c_->read(address, reg); !r) return r;
    if (reg[0] != 0)
        return std::unexpected(Error{ErrorCode::IspProtocol,
            "debug-port UART register read back non-zero"});
    for (uint8_t byte : kLeave) {
        const std::array<uint8_t, 1> single{byte};
        if (auto r = i2c_->write(address, single); !r) return r;
    }
    return {};
}

Result<void> MstarIsp::enter() {
    debugPortNote_.clear();
    if (debugPortInit_) {
        // A port that already ACKs has been unlocked (e.g. --stay-in-isp earlier).
        std::array<uint8_t, 1> probe{};
        if (i2c_->read(kDebugPortAddress, probe)) {
            debugPortNote_ = "debug port 0x59 already answers; SERDB unlock skipped";
        } else if (auto r = unlockDebugPort(); !r) {
            debugPortNote_ = "SERDB unlock failed (" + r.error().message + "); continuing";
        } else {
            debugPortNote_ = "SERDB unlock sent to debug port 0x59";
        }
    }
    auto result = i2c_->write(ispAddress_, kActivationString);
    if (result || result.error().code != ErrorCode::I2cNack) return result;

    // An already active ISP slave can NACK the activation string as an unknown
    // command. Confirm its documented idle response instead of ignoring NACKs
    // or retrying the string. This also permits reconnecting after --stay-in-isp.
    const std::array<uint8_t, 1> command{static_cast<uint8_t>(MstarDdcCommand::Status)};
    std::array<uint8_t, 1> status{};
    auto check = i2c_->writeRead(ispAddress_, command, status);
    // An interrupted run or a refused SPI_END leaves a transaction open, and the
    // ISP then refuses activation. Close it and look again.
    if (check && status[0] == kStatusSpiOpen && releaseSpi()) {
        status = {};
        check = i2c_->writeRead(ispAddress_, command, status);
    }
    if (check && status[0] == kStatusIdle) return {};
    if (!check) result.error().message += "; ISP status check failed: " + check.error().message;
    else result.error().message += "; ISP status did not confirm an active idle interface";
    return result;
}

Result<void> MstarIsp::leave() {
    std::array<uint8_t, 1> payload{static_cast<uint8_t>(MstarDdcCommand::Reset)};
    return i2c_->write(ispAddress_, payload);
}

// SPI_END only releases chip-select, so unlike a payload it is safe to repeat.
bool MstarIsp::releaseSpi() {
    const std::array<uint8_t, 1> end{static_cast<uint8_t>(MstarDdcCommand::SpiEnd)};
    for (int attempt = 0; attempt < kReleaseAttempts; ++attempt) {
        std::this_thread::sleep_for(kReleasePause);
        if (i2c_->write(ispAddress_, end)) return true;
    }
    return false;
}

Result<void> MstarIsp::transaction(
    std::span<const uint8_t> tx,
    std::span<uint8_t> rx
) {
    std::vector<uint8_t> writePayload;
    writePayload.reserve(tx.size() + 1);
    writePayload.push_back(static_cast<uint8_t>(MstarDdcCommand::SpiWrite));
    writePayload.insert(writePayload.end(), tx.begin(), tx.end());

    const std::array<uint8_t, 1> readCommand{static_cast<uint8_t>(MstarDdcCommand::SpiRead)};
    const std::array<uint8_t, 1> endCommand{static_cast<uint8_t>(MstarDdcCommand::SpiEnd)};
    const std::array<I2cMessage, 2> body{{{writePayload, {}}, {readCommand, rx}}};

    // A failed transfer may still have reached the target and asserted SPI CS.
    // SPI_END is the release message: it follows every transfer, and no payload
    // is ever retried. Keep the original transfer error if releasing CS also fails.
    auto [result, endResult] = i2c_->transfer(
        ispAddress_, std::span(body).first(rx.empty() ? 1 : 2), endCommand);
    if (!endResult) {
        // A refused SPI_END leaves the ISP busy, refusing even exit. Keep
        // offering it, but still report the failure: the bus was disturbed.
        if (endResult.error().code == ErrorCode::I2cNack) (void)releaseSpi();
        if (result) {
            return std::unexpected(Error{
                endResult.error().code, "SPI_END failed: " + endResult.error().message});
        }
        result.error().message += "; SPI_END also failed: " + endResult.error().message;
    }
    return result;
}

} // namespace mstar
