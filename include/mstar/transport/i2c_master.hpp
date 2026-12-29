#pragma once

#include <cstdint>
#include <span>

#include "mstar/result.hpp"

namespace mstar {

/// One message of a transfer(): START, address+W, tx..., then if rx is not empty
/// REPEATED START, address+R, rx..., and STOP.
struct I2cMessage {
    std::span<const uint8_t> tx;
    std::span<uint8_t> rx;
};

/// Outcome of a transfer(), split so that a cleanup failure never hides the
/// failure that preceded it.
struct I2cTransferResult {
    Result<void> body;
    Result<void> release;
};

/// Generic I2C master. Implementations must not leak vendor-specific
/// handles or status types (FT_HANDLE, FT_STATUS, libusb types, ...).
class I2cMaster {
public:
    virtual ~I2cMaster() = default;

    virtual Result<void> setClock(uint32_t hz) = 0;

    virtual Result<void> write(
        uint8_t address,
        std::span<const uint8_t> data
    ) = 0;

    virtual Result<void> read(
        uint8_t address,
        std::span<uint8_t> data
    ) = 0;

    /// START, address+W, tx..., REPEATED START, address+R, rx..., STOP.
    virtual Result<void> writeRead(
        uint8_t address,
        std::span<const uint8_t> tx,
        std::span<uint8_t> rx
    ) = 0;

    /// Sends the `body` messages and then the closing `release` write, all to one
    /// slave. `release` is sent exactly once even when the body fails, and nothing
    /// is retried. This default stops the body at its first failed message; a
    /// transport that queues the whole sequence as one USB transaction cannot, and
    /// reports a NACK only after everything has been clocked out.
    virtual I2cTransferResult transfer(
        uint8_t address,
        std::span<const I2cMessage> body,
        std::span<const uint8_t> release
    ) {
        Result<void> result;
        for (const auto& message : body) {
            result = message.rx.empty() ? write(address, message.tx)
                                        : writeRead(address, message.tx, message.rx);
            if (!result) break;
        }
        return {result, write(address, release)};
    }
};

} // namespace mstar
