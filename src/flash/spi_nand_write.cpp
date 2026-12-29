#include "mstar/flash/spi_nand.hpp"

#include <algorithm>
#include <array>
#include <fmt/format.h>

namespace mstar {
namespace {
auto fail(ErrorCode code, std::string message) {
    return std::unexpected(Error{code, std::move(message)});
}
bool giga(NandEccProfile profile) {
    return profile == NandEccProfile::Gd5f2gm7 || profile == NandEccProfile::Gd5f1gm9;
}
std::array<uint8_t, 4> rowCommand(uint8_t opcode, uint32_t page) {
    return {opcode, static_cast<uint8_t>(page >> 16), static_cast<uint8_t>(page >> 8),
            static_cast<uint8_t>(page)};
}
Result<void> withCleanup(Result<void> result, Result<void> cleanup, const char* name) {
    if (!cleanup) {
        if (result) return cleanup;
        result.error().message += std::string("; ") + name + ": " + cleanup.error().message;
    }
    return result;
}
}

Result<void> SpiNand::restoreRawEcc() {
    if (!rawEccPending_) return {};
    auto config = getFeature(0xB0);
    if (!config) return std::unexpected(config.error());
    const uint8_t unchangedMask = configWriteMask_ & ~0x10;
    if ((*config & unchangedMask) != (rawConfigBefore_ & unchangedMask))
        return fail(ErrorCode::FlashProtocol, fmt::format(
            "Raw-read configuration changed before ECC restoration: B0 before={:#04x}, read={:#04x}; refusing to rewrite unexpected mode/lock bits",
            rawConfigBefore_, *config));
    if (!(*config & 0x10)) {
        if (auto r = setFeature(0xB0, rawConfigBefore_ & configWriteMask_); !r) return r;
        if (auto r = waitReady(); !r) return std::unexpected(r.error());
        config = getFeature(0xB0);
        if (!config) return std::unexpected(config.error());
    }
    if ((*config & configWriteMask_) != (rawConfigBefore_ & configWriteMask_))
        return fail(ErrorCode::FlashProtocol, fmt::format(
            "Failed to restore ECC after raw read: B0 expected={:#04x}, read={:#04x}",
            rawConfigBefore_ & configWriteMask_, *config));
    rawEccPending_ = false;
    return {};
}

Result<void> SpiNand::withEccDisabled(uint32_t page, const std::function<Result<void>()>& body) {
    if (auto r = checkReadConfiguration(); !r) return r;
    auto config = getFeature(0xB0);
    if (!config) return std::unexpected(config.error());
    const uint8_t required = readPart_->eccProfile == NandEccProfile::Gd5f2gm7 ? 0x10 : 0x18;
    const uint8_t prepared = (originalConfig_ | required) & configWriteMask_;
    if ((*config & configWriteMask_) != prepared)
        return fail(ErrorCode::FlashProtocol, fmt::format(
            "Configuration changed before raw read for {} at page {}: B0 expected={:#04x}, read={:#04x}",
            readPart_->model, page, prepared, *config));
    rawConfigBefore_ = *config;
    rawEccPending_ = true; // a failed feature write may still reach the chip
    auto result = [&]() -> Result<void> {
        if (auto r = setFeature(0xB0, (*config & ~0x10) & configWriteMask_); !r) return r;
        if (auto r = waitReady(); !r) return std::unexpected(r.error());
        auto actual = getFeature(0xB0);
        if (!actual) return std::unexpected(actual.error());
        // Preserve the previously verified read mode and all defined settings.
        const uint8_t expected = (*config & ~0x10) & configWriteMask_;
        if ((*actual & configWriteMask_) != expected)
            return fail(ErrorCode::FlashProtocol, fmt::format(
                "Failed to verify raw-read configuration for {} at page {}: B0 before={:#04x}, written={:#04x}, read={:#04x}, mask={:#04x}",
                readPart_->model, page, *config, expected, *actual, configWriteMask_));
        return body();
    }();
    return withCleanup(result, restoreRawEcc(), "ECC restoration");
}

Result<void> SpiNand::loadAndReadCache(uint32_t page, uint16_t column, std::span<uint8_t> data) {
    if (auto r = bus_->transaction(rowCommand(0x13, page), {}); !r) return r;
    if (auto r = waitReady(); !r) return std::unexpected(r.error());
    const std::array<uint8_t, 4> command{0x03, static_cast<uint8_t>(column >> 8),
                                       static_cast<uint8_t>(column), 0};
    return bus_->transaction(command, data);
}

Result<void> SpiNand::readRawSlice(uint32_t page, uint16_t column, std::span<uint8_t> data) {
    if (!readPart_ || page >= uint64_t(readPart_->geometry.pagesPerBlock) * readPart_->geometry.blocksPerLun ||
        uint64_t(column) + data.size() > uint64_t(readPart_->geometry.pageSize) + readPart_->geometry.oobSize)
        return fail(ErrorCode::InvalidArgument, "Invalid raw NAND page/range");
    return withEccDisabled(page, [&] { return loadAndReadCache(page, column, data); });
}

Result<void> SpiNand::readRawPage(uint32_t page, std::span<uint8_t> buffer) {
    if (!readPart_ || buffer.size() != uint64_t(readPart_->geometry.pageSize) + readPart_->geometry.oobSize)
        return fail(ErrorCode::InvalidArgument, "Raw backup buffer must include main and physical spare area");
    return readRawSlice(page, 0, buffer);
}

Result<std::vector<uint32_t>> SpiNand::findBadBlocks(
    std::span<const uint32_t> blocks, const std::function<void(uint32_t)>& progress) {
    if (!readPart_ || readPart_->geometry.pagesPerBlock < 2 ||
        std::any_of(blocks.begin(), blocks.end(),
                    [&](uint32_t block) { return block >= readPart_->geometry.blocksPerLun; }))
        return fail(ErrorCode::InvalidArgument, "Invalid NAND block index");
    std::vector<uint32_t> marked, unmarked;
    if (blocks.empty()) return marked;
    const auto pagesPerBlock = readPart_->geometry.pagesPerBlock;
    const auto column = static_cast<uint16_t>(readPart_->geometry.pageSize);
    const size_t count = readPart_->eccProfile == NandEccProfile::W25n01gv ? 2 : 1;
    auto scan = [&]() -> Result<void> {
        for (const auto block : blocks) {
            bool bad = false;
            // Factory markers are on page 0; also respect page-1 markers used by NAND
            // software. Never interpret main-area byte 0 as a marker on a used device.
            for (uint32_t p = block * pagesPerBlock; !bad && p < block * pagesPerBlock + 2; ++p) {
                std::array<uint8_t, 2> marker{};
                auto bytes = std::span(marker).first(count);
                if (auto r = loadAndReadCache(p, column, bytes); !r) return r;
                bad = std::any_of(bytes.begin(), bytes.end(), [](uint8_t value) { return value != 0xFF; });
            }
            (bad ? marked : unmarked).push_back(block);
            if (progress) progress(block);
        }
        // One ECC-off covers many page reads here. Do not assume every part
        // keeps it off: read it back before trusting any of the markers.
        auto config = getFeature(0xB0);
        if (!config) return std::unexpected(config.error());
        if (*config & 0x10)
            return fail(ErrorCode::FlashProtocol, fmt::format(
                "{} did not keep ECC off during the marker scan: B0={:#04x}", readPart_->model, *config));
        return {};
    };
    if (auto r = withEccDisabled(blocks.front() * pagesPerBlock, scan); !r)
        return std::unexpected(r.error());
    // Trust the results only after the whole scan and the ECC restore succeeded.
    for (const auto block : unmarked) unmarked_[block] = true;
    return marked;
}

Result<bool> SpiNand::isBadBlock(uint32_t block) {
    auto marked = findBadBlocks({&block, 1});
    if (!marked) return std::unexpected(marked.error());
    return !marked->empty();
}

Result<void> SpiNand::configureWrite() {
    if (auto r = checkReadConfiguration(); !r) return r;
    if (auto r = restoreWriteConfiguration(); !r) return r;
    // Clear volatile BP/INV/CMP (GigaDevice), or BP/TB (Winbond). Preserve
    // register locks, hardware WP control, and all unrelated defined bits.
    protectionMask_ = giga(readPart_->eccProfile) ? 0x3E : 0x7C;
    protectionWriteMask_ = giga(readPart_->eccProfile) ? 0xBE : 0xFF;
    auto protection = getFeature(0xA0);
    if (!protection) return std::unexpected(protection.error());
    originalProtection_ = *protection;
    changedProtectionMask_ = *protection & protectionMask_;
    if (changedProtectionMask_) {
        if (auto r = setFeature(0xA0, (*protection & ~protectionMask_) & protectionWriteMask_); !r) return r;
        if (auto r = waitReady(); !r) return std::unexpected(r.error());
        protection = getFeature(0xA0);
        if (!protection) return std::unexpected(protection.error());
    }
    if (*protection & protectionMask_)
        return fail(ErrorCode::FlashProtocol, "Flash remains write-protected; unlock readback failed");
    writeConfigured_ = true;
    return {};
}

Result<void> SpiNand::writeDisable() {
    const std::array<uint8_t, 1> command{0x04};
    if (auto r = bus_->transaction(command, {}); !r) return r;
    auto status = getFeature(0xC0);
    if (!status) return std::unexpected(status.error());
    if (*status & 3) return fail(ErrorCode::FlashProtocol, "Flash is still busy or write-enabled after WRDI");
    writeTouched_ = false;
    return {};
}

Result<void> SpiNand::restoreWriteConfiguration() {
    writeConfigured_ = false;
    nextProgramPage_.reset();
    Result<void> result;
    if (writeTouched_) result = writeDisable();
    auto restoreProtection = [&]() -> Result<void> {
        if (!changedProtectionMask_) return {};
        auto protection = getFeature(0xA0);
        if (!protection) return std::unexpected(protection.error());
        if ((*protection & changedProtectionMask_) != (originalProtection_ & changedProtectionMask_)) {
            const uint8_t updated = ((*protection & ~changedProtectionMask_) |
                                    (originalProtection_ & changedProtectionMask_)) & protectionWriteMask_;
            if (auto r = setFeature(0xA0, updated); !r) return r;
            if (auto r = waitReady(); !r) return std::unexpected(r.error());
            protection = getFeature(0xA0);
            if (!protection) return std::unexpected(protection.error());
        }
        if ((*protection & changedProtectionMask_) != (originalProtection_ & changedProtectionMask_))
            return fail(ErrorCode::FlashProtocol, "Failed to restore flash block protection");
        changedProtectionMask_ = 0;
        return {};
    };
    return withCleanup(result, restoreProtection(), "block protection restoration");
}

Result<void> SpiNand::checkWriteConfiguration() {
    if (!writeConfigured_) return fail(ErrorCode::FlashProtocol, "configureWrite must succeed before erase/program");
    if (auto r = checkReadConfiguration(); !r) return r;
    auto protection = getFeature(0xA0);
    if (!protection) return std::unexpected(protection.error());
    if (*protection & protectionMask_) return fail(ErrorCode::FlashProtocol, "Flash block protection changed");
    auto ready = waitReady();
    if (!ready) return std::unexpected(ready.error());
    return {};
}

Result<void> SpiNand::writeEnable() {
    writeTouched_ = true;
    const std::array<uint8_t, 1> command{0x06};
    if (auto r = bus_->transaction(command, {}); !r) return r;
    auto status = getFeature(0xC0);
    if (!status) return std::unexpected(status.error());
    if ((*status & 3) != 2) return fail(ErrorCode::FlashProtocol, "Flash did not set WEL before erase/program");
    return {};
}

Result<void> SpiNand::finishMutation(Result<void> result) {
    // Where the part is known to clear WEL itself, the caller has already seen
    // it clear and success needs no WRDI here; restoreWriteConfiguration still
    // sends one at the end of the session.
    if (!result || !readPart_->welClearsAfterProgramErase)
        result = withCleanup(result, writeDisable(), "WRDI");
    if (!result) {
        writeConfigured_ = false;
        nextProgramPage_.reset();
    }
    return result;
}

Result<void> SpiNand::eraseBlock(uint32_t block) {
    if (!readPart_ || block >= readPart_->geometry.blocksPerLun)
        return fail(ErrorCode::InvalidArgument, "Invalid NAND erase block");
    if (auto r = checkWriteConfiguration(); !r) return r;
    if (!unmarked_[block]) {
        auto bad = isBadBlock(block);
        if (!bad) return std::unexpected(bad.error());
        if (*bad) return fail(ErrorCode::BadBlock, fmt::format("Refusing to erase marked block {}", block));
    }
    nextProgramPage_.reset();
    const auto page = block * readPart_->geometry.pagesPerBlock;
    auto result = [&]() -> Result<void> {
        if (auto r = writeEnable(); !r) return r;
        if (auto r = bus_->transaction(rowCommand(0xD8, page), {}); !r) return r;
        auto status = waitReady();
        if (!status) return std::unexpected(status.error());
        if (*status & 4) return fail(ErrorCode::FlashProtocol, fmt::format("E-FAIL erasing block {}", block));
        if (readPart_->welClearsAfterProgramErase && (*status & 2)) return fail(ErrorCode::FlashProtocol,
            fmt::format("Erase of block {} did not run (WEL still set)", block));
        return {};
    }();
    result = finishMutation(result);
    if (result) {
        nextProgramPage_ = page;
        programEndPage_ = page + readPart_->geometry.pagesPerBlock;
    }
    return result;
}

Result<void> SpiNand::programPage(uint32_t page, std::span<const uint8_t> data) {
    if (!readPart_ || data.size() != readPart_->geometry.pageSize ||
        !nextProgramPage_ || page != *nextProgramPage_ || page >= programEndPage_)
        return fail(ErrorCode::InvalidArgument, "Program full pages in ascending order in a freshly erased block");
    // Configuration and protection were read when this block was erased. A raw
    // read that could not restore ECC since then must still stop programming.
    if (rawEccPending_) return fail(ErrorCode::FlashProtocol, "SPI-NAND read configuration is not ready");
    std::vector<uint8_t> load{0x02, 0, 0};
    load.insert(load.end(), data.begin(), data.end());
    // 02h replaces the cache and initializes unloaded spare bytes to FF.
    // Follow manufacturer ordering: GigaDevice load then WREN; Winbond WREN then load.
    writeTouched_ = true;
    auto result = [&]() -> Result<void> {
        const bool loadFirst = giga(readPart_->eccProfile);
        if (!loadFirst) { if (auto r = writeEnable(); !r) return r; }
        if (auto r = bus_->transaction(load, {}); !r) return r;
        if (loadFirst) { if (auto r = writeEnable(); !r) return r; }
        if (auto r = bus_->transaction(rowCommand(0x10, page), {}); !r) return r;
        auto status = waitReady();
        if (!status) return std::unexpected(status.error());
        if (*status & 8) return fail(ErrorCode::FlashProtocol, fmt::format("P-FAIL programming page {}", page));
        if (readPart_->welClearsAfterProgramErase && (*status & 2)) return fail(ErrorCode::FlashProtocol,
            fmt::format("Program of page {} did not run (WEL still set)", page));
        return {};
    }();
    result = finishMutation(result);
    if (result) ++*nextProgramPage_;
    return result;
}

Result<EccReport> SpiNand::verifyPage(uint32_t page, std::span<const uint8_t> expected) {
    if (!readPart_ || expected.size() != readPart_->geometry.pageSize)
        return fail(ErrorCode::InvalidArgument, "Verify requires a full main-area page");
    std::vector<uint8_t> actual(expected.size());
    auto result = readPage(page, actual);
    if (!result) return result;
    const auto mismatch = std::mismatch(actual.begin(), actual.end(), expected.begin());
    if (mismatch.first != actual.end())
        return fail(ErrorCode::VerifyMismatch,
                    fmt::format("Verify mismatch at page {}, byte {}", page, mismatch.first - actual.begin()));
    return result;
}
} // namespace mstar
