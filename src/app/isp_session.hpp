#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <thread>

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

/// Run a setup step that sends no erase or program command, again if it fails:
/// a booting target can refuse commands for a moment. ISP is re-entered between
/// tries, as for identification. The step must set up everything it relies on.
inline Result<void> retrySetup(
    MstarIsp& isp, bool serdbInit, uint32_t attempts, const std::function<Result<void>()>& step) {
    attempts = std::max<uint32_t>(attempts, 1);
    auto result = step();
    for (uint32_t attempt = 2; !result && attempt <= attempts; ++attempt) {
        fmt::println(stderr, "Setup attempt {} of {} failed: {}; re-entering ISP and retrying",
                     attempt - 1, attempts, result.error().message);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (auto entered = enterIsp(isp, serdbInit); !entered) result = entered;
        else result = step();
    }
    return result;
}

} // namespace mstar::app
