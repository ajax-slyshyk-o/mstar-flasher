#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <span>
#include <vector>

#include <CLI/CLI.hpp>
#include <fmt/format.h>
#include "write_commands.hpp"
#include "isp_session.hpp"

#include "mstar/flash/flash_table.hpp"
#include "mstar/flash/spi_nand.hpp"
#include "mstar/isp/mstar_isp.hpp"
#include "mstar/transport/tracing_i2c.hpp"

#ifdef MSTAR_ENABLE_FTDI
#include "mstar/transport/ftdi/ftdi_i2c.hpp"
#endif

namespace {

std::string hexBytes(std::span<const uint8_t> bytes) {
    std::string result;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i != 0) result += ' ';
        result += fmt::format("{:02X}", bytes[i]);
    }
    return result;
}

uint64_t totalPages(const mstar::NandGeometry& geometry) {
    return uint64_t(geometry.pagesPerBlock) * geometry.blocksPerLun * geometry.luns;
}

int runList() {
#ifdef MSTAR_ENABLE_FTDI
    auto devices = mstar::ftdi::FtdiI2c::enumerate();
    if (!devices) {
        fmt::println(stderr, "Failed to enumerate FTDI devices: {}", devices.error().message);
        return 1;
    }
    if (devices->empty()) {
        fmt::println("No FTDI programmer devices found.");
        return 0;
    }
    for (const auto& dev : *devices) {
        fmt::println("Programmer:");
        fmt::println("  FTDI device: {}", dev.kind);
        fmt::println("  Description: {}", dev.description.empty() ? "-" : dev.description);
        fmt::println("  Serial: {}", dev.serial.empty() ? "-" : dev.serial);
        fmt::println("  Channel: {}", dev.location.empty() ? "-" : dev.location);
        if (!dev.usbLocation.empty()) {
            fmt::println("  USB location: {}", dev.usbLocation);
        }
        if (dev.comPort) {
            fmt::println("  COM port: COM{}", *dev.comPort);
        }
        if (dev.inUse) {
            fmt::println(
                "  Note: held open by another process/driver (fields above may be incomplete)");
        }
        if (!dev.accessError.empty()) {
            fmt::println("  Note: {} (device details may be incomplete)", dev.accessError);
        }
        fmt::println("");
    }
    return 0;
#else
    fmt::println("No programmer backends are enabled in this build.");
    return 0;
#endif
}

int runProbe(const std::string& serial, uint8_t ispAddress, uint32_t i2cClockHz,
             bool stayInIsp, bool traceI2c, bool serdbInit) {
#ifdef MSTAR_ENABLE_FTDI
    mstar::ProgrammerSelector selector;
    if (!serial.empty()) {
        selector.serial = serial;
    }

    auto i2c = mstar::ftdi::FtdiI2c::open(selector);
    if (!i2c) {
        fmt::println(stderr, "Failed to open FTDI I2C channel: {}", i2c.error().message);
        return 1;
    }

    mstar::TracingI2cMaster bus(*i2c, traceI2c ? &std::cerr : nullptr);
    if (auto result = bus.setClock(i2cClockHz); !result) {
        fmt::println(stderr, "Failed to set I2C clock: {}", result.error().message);
        return 1;
    }

    fmt::println("Target:");
    fmt::println("  MStar ISP address: {:#x}", ispAddress);

    mstar::MstarIsp isp(bus, ispAddress);

    if (auto result = mstar::app::enterIsp(isp, serdbInit); !result) {
        fmt::println("  ISP activation: FAILED ({})", result.error().message);
        return 1;
    }
    fmt::println("  ISP activation: OK");
    fmt::println("");

    mstar::SpiNand nand(isp);

    auto resetResult = nand.reset();
    std::array<uint8_t, 8> jedecId{};
    auto readResult = resetResult ? nand.readJedecId(jedecId) : resetResult;

    // Best-effort: release the SoC from ISP mode whether or not the JEDEC
    // ID read below succeeded, unless the caller explicitly asked to stay
    // in ISP mode (--stay-in-isp) to chain further commands without the
    // target resuming execution and contending for the SPI bus in between.
    if (stayInIsp) {
        fmt::println("Note: --stay-in-isp set; target left halted in MStar ISP mode.");
    } else if (auto leaveResult = isp.leave(); !leaveResult) {
        fmt::println(stderr, "Warning: failed to leave MStar ISP mode: {}",
                      leaveResult.error().message);
    }

    if (!readResult) {
        fmt::println(stderr, "Failed to read flash JEDEC ID: {}", readResult.error().message);
        return 1;
    }

    fmt::println("Flash:");

    auto part = mstar::lookupFlashPart(jedecId);
    if (part) {
        // Only idLength bytes are the chip's actual ID; the rest of the
        // buffer is the ID stream repeating (harmless, but not part of
        // the ID itself), so trim it once we know how many bytes matter.
        fmt::println("  JEDEC ID: {}", hexBytes(std::span(jedecId).first(part->idLength)));
        fmt::println("  Type: SPI-NAND");
        fmt::println("  Model: {} {}", part->vendor, part->model);
        uint64_t capacityBytes = totalPages(part->geometry) * part->geometry.pageSize;
        fmt::println("  Capacity: {} MiB", capacityBytes / (1024 * 1024));
    } else {
        // Unknown part: show every byte read, since idLength isn't known
        // and the extra bytes may help identify it against a datasheet.
        fmt::println("  JEDEC ID: {}", hexBytes(jedecId));
        fmt::println("  Type: Unknown (no matching entry in the flash table)");
    }
    return 0;
#else
    (void)serial;
    (void)ispAddress;
    (void)i2cClockHz;
    (void)traceI2c;
    (void)stayInIsp;
    (void)serdbInit;
    fmt::println("No programmer backends are enabled in this build.");
    return 1;
#endif
}

int runRead(
    const std::string& serial,
    uint8_t ispAddress,
    uint32_t i2cClockHz,
    const std::string& outputPath,
    uint64_t offset,
    uint64_t size,
    bool stayInIsp,
    bool fillOnEccError,
    bool traceI2c,
    bool serdbInit,
    uint32_t identifyAttempts
) {
#ifdef MSTAR_ENABLE_FTDI
    mstar::ProgrammerSelector selector;
    if (!serial.empty()) {
        selector.serial = serial;
    }

    auto i2c = mstar::ftdi::FtdiI2c::open(selector);
    if (!i2c) {
        fmt::println(stderr, "Failed to open FTDI I2C channel: {}", i2c.error().message);
        return 1;
    }

    mstar::TracingI2cMaster bus(*i2c, traceI2c ? &std::cerr : nullptr);
    if (auto result = bus.setClock(i2cClockHz); !result) {
        fmt::println(stderr, "Failed to set I2C clock: {}", result.error().message);
        return 1;
    }

    mstar::MstarIsp isp(bus, ispAddress);
    if (auto result = mstar::app::enterIsp(isp, serdbInit); !result) {
        fmt::println(stderr, "Failed to enter MStar ISP mode: {}", result.error().message);
        return 1;
    }

    mstar::SpiNand nand(isp);

    // Restore temporary flash configuration before releasing the SoC on every
    // exit path. A failed configuration write may still have reached the chip.
    // Best-effort: release the SoC from ISP mode on every exit path, unless
    // the caller explicitly asked to stay in ISP mode (--stay-in-isp) to
    // chain further commands without the target resuming execution and
    // contending for the SPI bus in between (see SpiNand::identify's
    // "Unrecognized flash JEDEC ID" failures observed when re-entering ISP
    // mode against an already-running target).
    auto maybeLeaveIsp = [&] {
        bool restored = true;
        if (auto result = nand.restoreReadConfiguration(); !result) {
            fmt::println(stderr, "Failed to restore flash read configuration: {}",
                         result.error().message);
            restored = false;
        }
        if (stayInIsp) {
            fmt::println("Note: --stay-in-isp set; target left halted in MStar ISP mode.");
        } else if (auto leaveResult = isp.leave(); !leaveResult) {
            fmt::println(stderr, "Warning: failed to leave MStar ISP mode: {}",
                          leaveResult.error().message);
        }
        return restored;
    };

    auto part = mstar::app::identifyFlash(nand, isp, serdbInit, identifyAttempts, false);
    if (!part) {
        fmt::println(stderr, "Failed to identify flash: {}", part.error().message);
        maybeLeaveIsp();
        return 1;
    }

    fmt::println("Flash: {} {} ({} bytes/page)", part->vendor, part->model,
                  part->geometry.pageSize);

    uint32_t pageSize = part->geometry.pageSize;
    uint64_t flashBytes = totalPages(part->geometry) * pageSize;

    if (offset > flashBytes) {
        fmt::println(stderr, "Offset {:#x} is beyond the end of the flash ({} bytes)", offset,
                      flashBytes);
        maybeLeaveIsp();
        return 1;
    }

    uint64_t readSize = (size == 0) ? (flashBytes - offset) : size;
    if (readSize > flashBytes - offset) {
        fmt::println(
            stderr, "Requested size {} at offset {:#x} exceeds the flash size ({} bytes)",
            readSize, offset, flashBytes);
        maybeLeaveIsp();
        return 1;
    }

    const auto configure = [&] { return nand.configureRead(*part); };
    if (auto result = mstar::app::retrySetup(isp, serdbInit, identifyAttempts, configure); !result) {
        fmt::println(stderr, "Failed to configure ECC-checked read: {}", result.error().message);
        maybeLeaveIsp();
        return 1;
    }

    std::ofstream out(outputPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        fmt::println(stderr, "Failed to open output file: {}", outputPath);
        maybeLeaveIsp();
        return 1;
    }

    // readPage only ever returns a whole page, so a sub-page offset/size
    // still requires reading the whole first/last page and slicing out
    // just the requested bytes.
    uint64_t startPage = readSize == 0 ? 0 : offset / pageSize;
    uint64_t endPage = readSize == 0 ? 0 : (offset + readSize - 1) / pageSize;
    uint64_t pagesRead = readSize == 0 ? 0 : (endPage - startPage + 1);

    std::vector<uint8_t> pageBuffer(pageSize);
    uint64_t badPages = 0;
    uint64_t cleanPages = 0;
    uint64_t correctedPages = 0;
    uint64_t thresholdPages = 0;
    uint64_t uncorrectablePages = 0;
    bool fatalError = false;

    for (uint64_t page = startPage; readSize > 0 && page <= endPage && !fatalError; ++page) {
        auto readResult = nand.readPage(static_cast<uint32_t>(page), pageBuffer);
        if (!readResult) {
            if (readResult.error().code == mstar::ErrorCode::EccUncorrectable) ++uncorrectablePages;
            if (readResult.error().code == mstar::ErrorCode::EccUncorrectable && fillOnEccError) {
                ++badPages;
                std::fill(pageBuffer.begin(), pageBuffer.end(), 0xFF);
                fmt::println(stderr, "Warning: page {} has uncorrectable ECC; filling with 0xFF",
                             page);
            } else {
                fmt::println(stderr, "Read failed at page {}: {}", page,
                              readResult.error().message);
                if (readResult.error().code == mstar::ErrorCode::EccUncorrectable) {
                    fmt::println(stderr,
                        "Use --fill-on-ecc-error to continue with 0xFF placeholders "
                        "(recovery dumps return exit code 2).");
                }
                fatalError = true;
                break;
            }
        } else if (readResult->state == mstar::EccState::Clean) {
            ++cleanPages;
        } else {
            ++correctedPages;
            const bool threshold = readResult->state == mstar::EccState::Threshold;
            if (threshold) ++thresholdPages;
            fmt::println(stderr,
                "ECC: page {} corrected (maximum {}..{} bit(s) per ECC step){}",
                page, readResult->correctedBitsMin, readResult->correctedBitsMax,
                threshold ? "; threshold exceeded or correction limit reached" : "");
        }

        uint64_t pageStartByte = page * pageSize;
        uint64_t sliceStart = std::max(offset, pageStartByte) - pageStartByte;
        uint64_t sliceEnd = std::min(offset + readSize, pageStartByte + pageSize) - pageStartByte;
        out.write(reinterpret_cast<const char*>(pageBuffer.data() + sliceStart),
                   static_cast<std::streamsize>(sliceEnd - sliceStart));
        if (!out) {
            fmt::println(stderr, "Failed to write output file {} at flash page {}", outputPath,
                         page);
            fatalError = true;
        }
    }

    // Buffered writes can appear successful until flush/close (e.g. disk full).
    // Always close, even after a read/write failure, and preserve the first error.
    out.flush();
    if (!out && !fatalError) {
        fmt::println(stderr, "Failed to flush output file: {}", outputPath);
        fatalError = true;
    }
    out.close();
    if (!out && !fatalError) {
        fmt::println(stderr, "Failed to close output file: {}", outputPath);
        fatalError = true;
    }

    if (!maybeLeaveIsp()) fatalError = true;
    fmt::println(stderr,
        "ECC summary: {} clean, {} corrected ({} threshold/max-strength), {} uncorrectable page(s)",
        cleanPages, correctedPages, thresholdPages, uncorrectablePages);

    if (fatalError) {
        fmt::println(stderr, "Read failed; output file {} may be incomplete.", outputPath);
        return 1;
    }

    if (badPages > 0) {
        fmt::println(stderr,
            "Recovery dump saved to {} ({} bytes): {} page(s) filled with 0xFF; "
            "data was lost (exit code 2).", outputPath, readSize, badPages);
        return 2;
    }
    fmt::println("Read {} bytes at offset {:#x} ({} pages) to {}", readSize, offset, pagesRead,
                  outputPath);
    return 0;
#else
    (void)serial;
    (void)ispAddress;
    (void)i2cClockHz;
    (void)traceI2c;
    (void)outputPath;
    (void)offset;
    (void)size;
    (void)stayInIsp;
    (void)fillOnEccError;
    (void)serdbInit;
    (void)identifyAttempts;
    fmt::println("No programmer backends are enabled in this build.");
    return 1;
#endif
}

// Milestone 2 hardware validation (see docs/BLUEPRINT.md, "Test B - I2C
// electrical activity"): a single-byte write with nothing above I2cMaster
// involved, so START/address/ACK/STOP can be inspected on a logic analyzer.
int runI2cTest(const std::string& serial, uint8_t i2cAddress, uint32_t i2cClockHz, bool traceI2c) {
#ifdef MSTAR_ENABLE_FTDI
    mstar::ProgrammerSelector selector;
    if (!serial.empty()) {
        selector.serial = serial;
    }

    auto i2c = mstar::ftdi::FtdiI2c::open(selector);
    if (!i2c) {
        fmt::println(stderr, "Failed to open FTDI I2C channel: {}", i2c.error().message);
        return 1;
    }

    mstar::TracingI2cMaster bus(*i2c, traceI2c ? &std::cerr : nullptr);
    if (auto result = bus.setClock(i2cClockHz); !result) {
        fmt::println(stderr, "Failed to set I2C clock: {}", result.error().message);
        return 1;
    }

    fmt::println("Probing I2C address {:#x} at {} Hz...", i2cAddress, i2cClockHz);
    fmt::println("Expect on a logic analyzer: START, address+W, ACK/NACK, STOP.");

    std::array<uint8_t, 1> probeByte{0x00};
    auto result = bus.write(i2cAddress, probeByte);
    if (!result) {
        fmt::println("No ACK ({})", result.error().message);
        return 1;
    }

    fmt::println("ACK received.");
    return 0;
#else
    (void)serial;
    (void)i2cAddress;
    (void)i2cClockHz;
    (void)traceI2c;
    fmt::println("No programmer backends are enabled in this build.");
    return 1;
#endif
}

} // namespace

int main(int argc, char** argv) {
    CLI::App app{"mstar-flasher: in-system programmer for MStar/SigmaStar SPI-NAND/NOR"};
    app.require_subcommand(1);

    app.add_subcommand("list", "List connected flashers")
        ->callback([] { std::exit(runList()); });

    auto* probe = app.add_subcommand("probe", "Identify the attached flash without modifying it");
    static std::string serial;
    static uint32_t ispAddress = 0x49;
    static uint32_t i2cClockHz = 100000;
    static bool probeStayInIsp = false;
    static bool probeTraceI2c = false;
    static bool probeSerdbInit = false;
    probe->add_flag("--trace-i2c", probeTraceI2c, "Trace I2C transactions to stderr");
    probe->add_option("--serial", serial, "Select programmer by serial number");
    probe->add_option("--i2c-address", ispAddress, "MStar ISP I2C address")->default_val(0x49);
    probe->add_option("--i2c-clock", i2cClockHz, "I2C clock in Hz")->default_val(100000);
    probe->add_flag(
        "--stay-in-isp", probeStayInIsp,
        "Don't release the target when done; keeps it halted so a following "
        "probe/read doesn't have to re-win the SPI bus from a running SoC");
    probe->add_flag("--serdb-init", probeSerdbInit,
        "EXPERIMENTAL: unlock the SoC debug port (SERDB sequence at I2C 0x59) before ISP activation");
    probe->callback([] {
        std::exit(runProbe(serial, static_cast<uint8_t>(ispAddress), i2cClockHz,
                           probeStayInIsp, probeTraceI2c, probeSerdbInit));
    });

    auto* read = app.add_subcommand("read", "Read part or all of the flash's main area to a file");
    static std::string readSerial;
    static uint32_t readIspAddress = 0x49;
    static uint32_t readI2cClockHz = 100000;
    static std::string readOutputPath;
    static uint64_t readOffset = 0;
    static uint64_t readSize = 0;
    static bool readStayInIsp = false;
    static bool readFillOnEccError = false;
    static bool readTraceI2c = false;
    static bool readSerdbInit = false;
    static uint32_t readIdentifyAttempts = 3;
    read->add_flag("--trace-i2c", readTraceI2c,
        "Trace I2C transactions to stderr (large buffers summarized)");
    read->add_option("output", readOutputPath, "Output file path")->required();
    read->add_option("--serial", readSerial, "Select programmer by serial number");
    read->add_option("--i2c-address", readIspAddress, "MStar ISP I2C address")->default_val(0x49);
    read->add_option("--i2c-clock", readI2cClockHz, "I2C clock in Hz")->default_val(100000);
    read->add_option("--offset", readOffset, "Byte offset to start reading from")
        ->default_val(0);
    read->add_option("--size", readSize, "Number of bytes to read (default: to end of flash)")
        ->default_val(0);
    read->add_flag("--fill-on-ecc-error", readFillOnEccError,
        "Continue after uncorrectable ECC, filling affected pages with 0xFF; "
        "returns exit code 2 if any page was replaced");
    read->add_flag(
        "--stay-in-isp", readStayInIsp,
        "Don't release the target when done; keeps it halted so a following "
        "probe/read doesn't have to re-win the SPI bus from a running SoC");
    read->add_flag("--serdb-init", readSerdbInit,
        "EXPERIMENTAL: unlock the SoC debug port (SERDB sequence at I2C 0x59) before ISP activation");
    read->add_option("--identify-attempts", readIdentifyAttempts,
        "Tries for identification and read-only setup, re-entering ISP between them (1 disables retry)")
        ->default_val(3)->check(CLI::Range(1, 20));
    read->callback([] {
        std::exit(runRead(
            readSerial, static_cast<uint8_t>(readIspAddress), readI2cClockHz, readOutputPath,
            readOffset, readSize, readStayInIsp, readFillOnEccError, readTraceI2c,
            readSerdbInit, readIdentifyAttempts));
    });

    auto* i2cTest = app.add_subcommand(
        "i2c-test", "Send a single I2C write to verify electrical activity on a logic analyzer");
    static std::string i2cTestSerial;
    static uint32_t i2cTestAddress = 0x49;
    static uint32_t i2cTestClockHz = 100000;
    static bool testTraceI2c = false;
    i2cTest->add_flag("--trace-i2c", testTraceI2c, "Trace I2C transactions to stderr");
    i2cTest->add_option("--serial", i2cTestSerial, "Select programmer by serial number");
    i2cTest->add_option("--i2c-address", i2cTestAddress, "I2C address to probe")
        ->default_val(0x49);
    i2cTest->add_option("--i2c-clock", i2cTestClockHz, "I2C clock in Hz")->default_val(100000);
    i2cTest->callback([] {
        std::exit(runI2cTest(i2cTestSerial, static_cast<uint8_t>(i2cTestAddress),
                             i2cTestClockHz, testTraceI2c));
    });

    addWriteCommands(app);
    CLI11_PARSE(app, argc, argv);
    return 0;
}
