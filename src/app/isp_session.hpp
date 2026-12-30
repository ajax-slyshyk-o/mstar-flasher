#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>

#include <fmt/format.h>

#include "mstar/flash/identify_retry.hpp"
#include "mstar/isp/mstar_isp.hpp"

namespace mstar::app {

/// Enter ISP mode, optionally unlocking the SoC debug port first (--serdb-init),
/// and report that step's outcome on stderr.
inline Result<void> enterIsp(MstarIsp& isp, bool serdbInit) {
    isp.setDebugPortInit(serdbInit);
    auto result = isp.enter();
    if (!isp.debugPortNote().empty()) fmt::println(stderr, "Debug port: {}", isp.debugPortNote());
    return result;
}

/// Identify with --identify-attempts retries, re-entering ISP between attempts.
inline Result<FlashPart> identifyFlash(
    SpiNand& nand, MstarIsp& isp, bool serdbInit, uint32_t attempts, bool confirm) {
    IdentifyPolicy policy;
    policy.attempts = attempts;
    policy.confirm = confirm;
    policy.log = [](const std::string& line) { fmt::println(stderr, "{}", line); };
    return identifyWithRetry(nand, [&] { return enterIsp(isp, serdbInit); }, policy);
}

} // namespace mstar::app
