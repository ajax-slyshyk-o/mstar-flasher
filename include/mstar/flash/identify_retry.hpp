#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

#include <fmt/format.h>

#include "mstar/flash/spi_nand.hpp"

namespace mstar {

struct IdentifyPolicy {
    /// Total tries; 1 disables retrying.
    uint32_t attempts = 3;
    /// Require a second JEDEC read that matches the identified part.
    bool confirm = false;
    std::chrono::milliseconds delay{200};
    /// Receives one line per failed attempt (optional).
    std::function<void(const std::string&)> log;
};

/// Identify the flash, retrying when the bus returns unreliable data.
/// Only read-only commands are issued before a successful return, so repeating
/// them is safe; nothing destructive may be sent until this returns a part.
/// `reenter` re-establishes ISP mode between attempts.
inline Result<FlashPart> identifyWithRetry(
    SpiNand& nand, const std::function<Result<void>()>& reenter, const IdentifyPolicy& policy) {
    const uint32_t attempts = std::max<uint32_t>(policy.attempts, 1);
    Error last{ErrorCode::FlashProtocol, "flash identification did not run"};
    for (uint32_t attempt = 1; attempt <= attempts; ++attempt) {
        if (attempt > 1) {
            if (policy.log)
                policy.log(fmt::format("Identification attempt {} of {} failed: {}; re-entering ISP "
                                       "and retrying", attempt - 1, attempts, last.message));
            std::this_thread::sleep_for(policy.delay);
            if (auto r = reenter(); !r)
                return std::unexpected(Error{r.error().code,
                    "ISP re-entry failed during identification retry: " + r.error().message +
                    "; previous error: " + last.message});
        }
        auto part = nand.identify();
        if (part && policy.confirm) {
            std::array<uint8_t, 8> id{};
            if (auto r = nand.readJedecId(id); !r) {
                part = std::unexpected(r.error());
            } else if (!std::equal(part->id.begin(), part->id.begin() + part->idLength, id.begin())) {
                part = std::unexpected(Error{ErrorCode::FlashProtocol,
                    "JEDEC ID changed between consecutive reads"});
            }
        }
        if (part) return part;
        last = part.error();
    }
    if (attempts > 1)
        last.message += fmt::format(" (after {} attempts; SPI data looks unreliable: power-cycle the "
                                    "target, try --stay-in-isp or --serdb-init)", attempts);
    return std::unexpected(last);
}

} // namespace mstar
