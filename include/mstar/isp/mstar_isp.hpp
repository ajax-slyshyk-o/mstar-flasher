#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "mstar/flash/spi_bus.hpp"
#include "mstar/result.hpp"
#include "mstar/transport/i2c_master.hpp"

namespace mstar {

/// MStar/SigmaStar DDC/ISP command bytes, sent as the first byte of the
/// I2C payload following ISP activation.
enum class MstarDdcCommand : uint8_t {
    SpiWrite = 0x10,
    SpiRead  = 0x11,
    SpiEnd   = 0x12,
    Status   = 0x20,
    Reset    = 0x24,
};

/// Exposes the SoC's internal SPI bus through the MStar ISP I2C slave.
class MstarIsp final : public SpiBus {
public:
    static constexpr uint8_t kDefaultIspAddress = 0x49;
    /// SoC debug port that routes the UART pins to the ISP bridge.
    static constexpr uint8_t kDebugPortAddress = 0x59;

    explicit MstarIsp(
        I2cMaster& i2c,
        uint8_t ispAddress = kDefaultIspAddress
    );

    /// EXPERIMENTAL, off by default. When enabled, enter() first unlocks the SoC
    /// debug port (the "SERDB" sequence microsnander sends to 0x59) unless that
    /// port already ACKs a one-byte read. Failure there is not fatal: it is
    /// recorded in debugPortNote() and activation proceeds as usual.
    void setDebugPortInit(bool enabled) { debugPortInit_ = enabled; }

    /// Human-readable outcome of the last debug-port step; empty if it did not run.
    const std::string& debugPortNote() const { return debugPortNote_; }

    /// Sends the "MSTAR" activation string in a single I2C transaction.
    /// If it is NACKed, accept an already active interface only after an
    /// acknowledged status read returns idle (0xC0), first closing a
    /// transaction left open (0x80) with 0x12; never retry activation.
    Result<void> enter();

    /// Sends the reset/exit command.
    Result<void> leave();

    /// Performs a single complete SPI transaction:
    ///   write:  0x10 <tx...>
    ///   if rx is non-empty: writeRead: 0x11 -> rx
    ///   write:  0x12
    /// The SPI chip-select is asserted for the whole transaction and
    /// released only by the trailing 0x12.
    /// Sends 0x12 even if a transfer fails, and repeats a NACKed 0x12 (it only
    /// releases chip-select); preserves the original error and appends any
    /// cleanup failure. Payloads are never retried.
    /// The messages go to I2cMaster::transfer() together, so a transport may
    /// queue all of them in one USB transaction.
    Result<void> transaction(
        std::span<const uint8_t> tx,
        std::span<uint8_t> rx
    ) override;

private:
    I2cMaster* i2c_;
    uint8_t ispAddress_;
    bool debugPortInit_ = false;
    std::string debugPortNote_;

    Result<void> unlockDebugPort();
    /// Offers 0x12 until it is accepted, for a bounded time.
    bool releaseSpi();
};

} // namespace mstar
