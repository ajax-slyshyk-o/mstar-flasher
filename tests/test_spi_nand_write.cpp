#include <array>
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "mstar/flash/identify_retry.hpp"
#include "mstar/flash/spi_nand.hpp"
#include "nand_model.hpp"

using namespace mstar;
using namespace mstar::test;

namespace {
void small(NandModel& bus) {
    bus.part.geometry.pageSize = 16;
    bus.part.geometry.oobSize = 8;
    bus.part.geometry.pagesPerBlock = 4;
    bus.part.geometry.blocksPerLun = 4;
}
unsigned count(const NandModel& bus, uint8_t opcode) {
    return static_cast<unsigned>(std::count_if(bus.commands.begin(), bus.commands.end(),
        [=](const auto& c) { return c[0] == opcode; }));
}
}

TEST_CASE("All profiles erase, program in order and verify real modeled data", "[nand_write]") {
    const auto profile = GENERATE(NandEccProfile::Gd5f2gm7, NandEccProfile::Gd5f1gm9,
        NandEccProfile::W25n01gv, NandEccProfile::W25n01kv, NandEccProfile::W25n02kv);
    NandModel bus;
    bus.select(profile);
    small(bus);
    const auto originalConfig = bus.config;
    const auto originalProtection = bus.protection;
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    REQUIRE(nand.eraseBlock(1));
    std::array<uint8_t, 16> data{};
    for (uint32_t page = 4; page < 8; ++page) {
        data.fill(static_cast<uint8_t>(page));
        REQUIRE(nand.programPage(page, data));
        REQUIRE(nand.verifyPage(page, data));
        CHECK_FALSE(bus.wel);
    }
    CHECK(bus.erases == 1);
    CHECK(bus.programs == 4);
    CHECK_FALSE(nand.programPage(8, data));
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.config == originalConfig);
    CHECK(bus.protection == originalProtection);
    CHECK(bus.contents(0)[0] == 0); // neighboring block unchanged
    CHECK(bus.contents(8)[0] == 136);
}

TEST_CASE("Marked blocks on either marker page cannot be erased", "[nand_write]") {
    const auto page = GENERATE(0u, 1u);
    const auto marker = GENERATE(uint8_t{0}, uint8_t{0xFE});
    NandModel bus;
    small(bus);
    bus.mark(2, page);
    bus.storage.at(2 * bus.part.geometry.pagesPerBlock + page)[bus.part.geometry.pageSize] = marker;
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    auto marked = nand.isBadBlock(2);
    REQUIRE(marked);
    CHECK(*marked);
    auto result = nand.eraseBlock(2);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::BadBlock);
    CHECK(count(bus, 0xD8) == 0);
    CHECK(count(bus, 0x06) == 0);
    CHECK(bus.config & 0x10);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("W25N01GV second spare marker byte is checked", "[nand_write]") {
    NandModel bus;
    bus.select(NandEccProfile::W25n01gv);
    small(bus);
    bus.mark(1, 0, 1);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    auto result = nand.isBadBlock(1);
    REQUIRE(result);
    CHECK(*result);
}

TEST_CASE("Raw backups include spare bytes and restore ECC after transport failure", "[nand_write]") {
    NandModel bus;
    small(bus);
    bus.mark(0);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    std::array<uint8_t, 24> raw{};
    SECTION("complete backup") {
        REQUIRE(nand.readRawPage(0, raw));
        CHECK(raw[1] == 1);
        CHECK(raw[16] == 0);
        CHECK(raw[17] == 0xFF);
    }
    SECTION("page read fails") { bus.failOpcode = 0x13; CHECK_FALSE(nand.readRawPage(0, raw)); }
    SECTION("cache read fails") { bus.failOpcode = 0x03; CHECK_FALSE(nand.readRawPage(0, raw)); }
    CHECK(bus.config == 0x10);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("Failed raw ECC restoration blocks further reads and writes", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    bus.failRawRestore = true;
    auto marker = nand.isBadBlock(0);
    REQUIRE_FALSE(marker);
    CHECK_FALSE(nand.configureWrite());
    CHECK_FALSE(nand.restoreReadConfiguration());
    bus.failRawRestore = false;
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.config == 0x10);
}

TEST_CASE("Raw ECC cleanup rejects unexpected register bits without writing them back", "[nand_write]") {
    NandModel bus;
    bus.select(NandEccProfile::W25n02kv);
    small(bus);
    bus.config = 0x19; // ECC, buffer mode, HOLD disable; observed on the board.
    bus.rawRestoreReadback = GENERATE(uint8_t{0xA1}, uint8_t{0x01}, uint8_t{0x11});
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    std::array<uint8_t, 24> raw{};
    auto result = nand.readRawPage(0, raw);
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("configuration changed") != std::string::npos);
    // Only the initial ECC-off write is allowed; never copy suspect lock/mode
    // bits from a faulty register read into SET FEATURE.
    CHECK(count(bus, 0x1F) == 1);
    CHECK(bus.config == 0x09);
    CHECK_FALSE(nand.configureWrite());
    REQUIRE(nand.restoreReadConfiguration()); // the next read is valid again
    CHECK(bus.config == 0x19);
    CHECK(bus.erases == 0);
    CHECK(bus.programs == 0);
}

TEST_CASE("Rejected ECC-off setup reports register values and never reads raw data", "[nand_write]") {
    NandModel bus;
    bus.select(NandEccProfile::W25n02kv);
    small(bus);
    bus.config = 0x19;
    bus.ignoreRawDisable = true;
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    std::array<uint8_t, 24> raw{};
    auto result = nand.readRawPage(0, raw);
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("B0 before=0x19, written=0x09, read=0x19") != std::string::npos);
    CHECK(count(bus, 0x13) == 0);
    CHECK(count(bus, 0x03) == 0);
    CHECK(count(bus, 0x1F) == 1); // no automatic replay of a failed setting
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.config == 0x19);
}

TEST_CASE("Raw setup refuses unexpected lock bits even with ECC and buffer mode enabled", "[nand_write]") {
    NandModel bus;
    bus.select(NandEccProfile::W25n02kv);
    small(bus);
    bus.config = 0x19;
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    bus.config = 0xB9;
    auto result = nand.isBadBlock(0);
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("B0 expected=0x19, read=0xb9") != std::string::npos);
    CHECK(count(bus, 0x1F) == 0);
    CHECK(count(bus, 0x13) == 0);
}

TEST_CASE("Write protection and WEL failures prevent erase", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    SECTION("unlock ignored") {
        bus.ignoreUnlock = true;
        CHECK_FALSE(nand.configureWrite());
        CHECK_FALSE(nand.eraseBlock(0));
    }
    SECTION("WREN ignored") {
        REQUIRE(nand.configureWrite());
        bus.ignoreWren = true;
        auto result = nand.eraseBlock(0);
        REQUIRE_FALSE(result);
        CHECK(result.error().message.find("WEL") != std::string::npos);
    }
    CHECK(bus.erases == 0);
    CHECK_FALSE(bus.wel);
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.protection == 0x3E);
}

TEST_CASE("E-FAIL, P-FAIL, timeout and mismatch are failures", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    SECTION("erase failure") {
        bus.failErase = true;
        auto r = nand.eraseBlock(0);
        REQUIRE_FALSE(r);
        CHECK(r.error().message.find("E-FAIL") != std::string::npos);
    }
    SECTION("busy timeout") {
        bus.stuckBusy = true;
        auto r = nand.eraseBlock(0);
        REQUIRE_FALSE(r);
        CHECK(r.error().code == ErrorCode::Timeout);
        CHECK(bus.erases == 0);
        bus.stuckBusy = false;
    }
    SECTION("program failure") {
        REQUIRE(nand.eraseBlock(0));
        bus.failProgram = true;
        std::array<uint8_t, 16> data{};
        auto r = nand.programPage(0, data);
        REQUIRE_FALSE(r);
        CHECK(r.error().message.find("P-FAIL") != std::string::npos);
    }
    SECTION("readback mismatch") {
        REQUIRE(nand.eraseBlock(0));
        std::array<uint8_t, 16> data{};
        REQUIRE(nand.programPage(0, data));
        bus.corruptVerify = true;
        auto r = nand.verifyPage(0, data);
        REQUIRE_FALSE(r);
        CHECK(r.error().code == ErrorCode::VerifyMismatch);
    }
    CHECK_FALSE(bus.wel);
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.protection == 0x3E);
}

TEST_CASE("No execute follows a failed load and ambiguous mutations are not retried", "[nand_write]") {
    const auto opcode = GENERATE(uint8_t{0x06}, uint8_t{0x02}, uint8_t{0x10});
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    REQUIRE(nand.eraseBlock(0));
    bus.commands.clear();
    bus.failOpcode = opcode;
    bus.failureAfterEffect = true;
    std::array<uint8_t, 16> data{};
    auto result = nand.programPage(0, data);
    REQUIRE_FALSE(result);
    CHECK(count(bus, opcode) == 1);
    CHECK(count(bus, 0x10) == (opcode == 0x10 ? 1 : 0));
    CHECK_FALSE(nand.programPage(0, data));
    CHECK_FALSE(bus.wel);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("Out-of-order, partial and unprepared programming is rejected", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    std::array<uint8_t, 16> data{};
    CHECK_FALSE(nand.programPage(0, data));
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    CHECK_FALSE(nand.programPage(0, data));
    REQUIRE(nand.eraseBlock(0));
    CHECK_FALSE(nand.programPage(1, data));
    CHECK_FALSE(nand.programPage(0, std::span(data).first(8)));
    REQUIRE(nand.programPage(0, data));
    CHECK_FALSE(nand.programPage(0, data));
    CHECK(bus.programs == 1);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("Protection restoration errors are visible", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    bus.ignoreProtectionRestore = true;
    auto result = nand.restoreReadConfiguration();
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("protection") != std::string::npos);
    bus.ignoreProtectionRestore = false;
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.protection == 0x3E);
}

TEST_CASE("Busy timeout after erase or program does not replay the operation", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    Result<void> result;
    SECTION("erase busy") {
        bus.busyAfterErase = true;
        result = nand.eraseBlock(0);
        CHECK(bus.erases == 1);
        CHECK(bus.programs == 0);
    }
    SECTION("program busy") {
        REQUIRE(nand.eraseBlock(0));
        bus.busyAfterProgram = true;
        std::array<uint8_t, 16> data{};
        result = nand.programPage(0, data);
        CHECK(bus.programs == 1);
    }
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::Timeout);
    CHECK(result.error().message.find("WRDI") != std::string::npos);
    bus.stuckBusy = false;
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.protection == 0x3E);
    CHECK_FALSE(bus.wel);
}

TEST_CASE("A failed erase acknowledgement is never retried", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    bus.failOpcode = 0xD8;
    bus.failureAfterEffect = true;
    auto result = nand.eraseBlock(0);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == ErrorCode::I2cTransfer);
    CHECK(bus.erases == 1);
    CHECK(count(bus, 0xD8) == 1);
    std::array<uint8_t, 16> data{};
    CHECK_FALSE(nand.programPage(0, data));
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("Raw-read recovery retains the original disabled ECC setting", "[nand_write]") {
    NandModel bus;
    small(bus);
    bus.config = 0;
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    bus.failRawRestore = true;
    CHECK_FALSE(nand.isBadBlock(0));
    CHECK_FALSE(nand.restoreReadConfiguration());
    bus.failRawRestore = false;
    REQUIRE(nand.restoreReadConfiguration());
    CHECK(bus.config == 0);
}

TEST_CASE("A marker scan switches ECC off once and spares erase a second read", "[nand_write]") {
    NandModel bus;
    small(bus);
    bus.mark(2);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    const std::array<uint32_t, 4> blocks{0, 1, 2, 3};
    std::vector<uint32_t> seen;
    bus.commands.clear();
    auto marked = nand.findBadBlocks(blocks, [&](uint32_t block) { seen.push_back(block); });
    REQUIRE(marked);
    CHECK(*marked == std::vector<uint32_t>{2});
    CHECK(seen == std::vector<uint32_t>{0, 1, 2, 3});
    CHECK(count(bus, 0x1F) == 2); // ECC off, ECC back on
    CHECK(count(bus, 0x13) == 7); // two pages per good block, one for the marked one
    CHECK(bus.config == 0x10);
    REQUIRE(nand.configureWrite());
    bus.commands.clear();
    REQUIRE(nand.eraseBlock(1));
    CHECK(count(bus, 0x13) == 0);
    CHECK(count(bus, 0x1F) == 0);
    bus.commands.clear();
    CHECK_FALSE(nand.eraseBlock(2)); // a marked block is read again, and refused
    CHECK(count(bus, 0xD8) == 0);
    // Ending the read session forgets the scan.
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    bus.commands.clear();
    REQUIRE(nand.eraseBlock(1));
    CHECK(count(bus, 0x13) == 2);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("A part that turns ECC back on during a marker scan is rejected", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    bus.eccReturnsAfterRead = true;
    const std::array<uint32_t, 2> blocks{0, 1};
    auto marked = nand.findBadBlocks(blocks);
    REQUIRE_FALSE(marked);
    CHECK(marked.error().message.find("did not keep ECC off") != std::string::npos);
    CHECK(bus.config == 0x10);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("A scan that cannot restore ECC is not remembered", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    bus.failRawRestore = true;
    const std::array<uint32_t, 2> blocks{0, 1};
    CHECK_FALSE(nand.findBadBlocks(blocks));
    bus.failRawRestore = false;
    REQUIRE(nand.restoreReadConfiguration());
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    bus.commands.clear();
    REQUIRE(nand.eraseBlock(0));
    CHECK(count(bus, 0x13) == 2);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("Only parts with a checked datasheet rely on WEL clearing itself", "[nand_write]") {
    for (const auto& part : builtinFlashTable()) {
        INFO(part.model);
        CHECK(part.welClearsAfterProgramErase == (part.model == "W25N01GV"));
    }
}

TEST_CASE("A programmed page skips WRDI only where WEL is known to clear", "[nand_write]") {
    const auto profile = GENERATE(NandEccProfile::Gd5f2gm7, NandEccProfile::Gd5f1gm9,
        NandEccProfile::W25n01gv, NandEccProfile::W25n01kv, NandEccProfile::W25n02kv);
    NandModel bus;
    bus.select(profile);
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    REQUIRE(nand.eraseBlock(0));
    bus.commands.clear();
    std::array<uint8_t, 16> data{};
    REQUIRE(nand.programPage(0, data));
    std::vector<uint8_t> opcodes;
    for (const auto& command : bus.commands) opcodes.push_back(command[0]);
    // The WEL check follows WREN; the model stays busy for one poll after execute.
    auto expected = bus.part.vendor == "GigaDevice"
        ? std::vector<uint8_t>{0x02, 0x06, 0x0F, 0x10, 0x0F, 0x0F}
        : std::vector<uint8_t>{0x06, 0x0F, 0x02, 0x10, 0x0F, 0x0F};
    if (profile != NandEccProfile::W25n01gv) expected.insert(expected.end(), {0x04, 0x0F});
    CHECK(opcodes == expected);
    REQUIRE(nand.restoreReadConfiguration());
    CHECK_FALSE(bus.wel);
}

TEST_CASE("An erase or program that never runs is detected through WEL", "[nand_write]") {
    NandModel bus;
    bus.select(NandEccProfile::W25n01gv);
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    Result<void> result;
    SECTION("erase") {
        bus.ignoreMutation = true;
        result = nand.eraseBlock(0);
    }
    SECTION("program") {
        REQUIRE(nand.eraseBlock(0));
        bus.ignoreMutation = true;
        std::array<uint8_t, 16> data{};
        result = nand.programPage(0, data);
    }
    REQUIRE_FALSE(result);
    CHECK(result.error().message.find("WEL still set") != std::string::npos);
    CHECK_FALSE(bus.wel);
    REQUIRE(nand.restoreReadConfiguration());
}

TEST_CASE("Programming stops while ECC restoration is pending", "[nand_write]") {
    NandModel bus;
    small(bus);
    SpiNand nand(bus);
    REQUIRE(nand.configureRead(bus.part));
    REQUIRE(nand.configureWrite());
    REQUIRE(nand.eraseBlock(0));
    bus.failRawRestore = true;
    CHECK_FALSE(nand.isBadBlock(1));
    bus.commands.clear();
    std::array<uint8_t, 16> data{};
    CHECK_FALSE(nand.programPage(0, data));
    CHECK(bus.commands.empty());
    bus.failRawRestore = false;
    REQUIRE(nand.restoreReadConfiguration());
}

namespace {
struct RetryFixture {
    NandModel bus;
    SpiNand nand{bus};
    unsigned reenters = 0;
    std::vector<std::string> logs;
    bool reenterFails = false;
    IdentifyPolicy policy;
    RetryFixture() {
        policy.delay = std::chrono::milliseconds(0);
        policy.log = [this](const std::string& line) { logs.push_back(line); };
    }
    Result<FlashPart> run() {
        return identifyWithRetry(nand, [this]() -> Result<void> {
            ++reenters;
            if (reenterFails) return std::unexpected(Error{ErrorCode::I2cNack, "no ACK"});
            return {};
        }, policy);
    }
};
bool onlyReadOnlyCommands(const NandModel& bus) {
    return std::all_of(bus.commands.begin(), bus.commands.end(),
        [](const auto& c) { return c[0] == 0xFF || c[0] == 0x9F || c[0] == 0x0F; });
}
}

TEST_CASE("Identification retries through noisy JEDEC reads", "[identify_retry]") {
    RetryFixture f;
    f.policy.attempts = 3;
    f.policy.confirm = true;
    f.bus.garbageIds = 2;
    auto part = f.run();
    REQUIRE(part);
    CHECK(part->model == f.bus.part.model);
    CHECK(f.reenters == 2);
    CHECK(f.logs.size() == 2);
    CHECK(onlyReadOnlyCommands(f.bus));
    CHECK(f.bus.erases == 0);
    CHECK(f.bus.programs == 0);
}

TEST_CASE("Identification gives up after the configured attempts", "[identify_retry]") {
    RetryFixture f;
    f.policy.attempts = 3;
    f.bus.garbageIds = 100;
    auto part = f.run();
    REQUIRE_FALSE(part);
    CHECK(part.error().code == ErrorCode::FlashUnknown);
    CHECK(part.error().message.find("after 3 attempts") != std::string::npos);
    CHECK(f.reenters == 2);
    CHECK(onlyReadOnlyCommands(f.bus));
}

TEST_CASE("One attempt means no retry and an unchanged message", "[identify_retry]") {
    RetryFixture f;
    f.policy.attempts = 1;
    f.bus.garbageIds = 1;
    auto part = f.run();
    REQUIRE_FALSE(part);
    CHECK(f.reenters == 0);
    CHECK(part.error().message.find("after") == std::string::npos);
    CHECK(part.error().message.find("Unrecognized flash JEDEC ID") == 0);
}

TEST_CASE("A confirmation read that disagrees triggers another attempt", "[identify_retry]") {
    RetryFixture f;
    f.policy.attempts = 2;
    f.policy.confirm = true;
    f.bus.garbageIdSkip = 1; // identify() reads fine, the confirmation read is noise
    f.bus.garbageIds = 1;
    REQUIRE(f.run());
    CHECK(f.reenters == 1);
    CHECK(f.logs.at(0).find("changed between consecutive reads") != std::string::npos);

    RetryFixture single;
    single.policy.attempts = 1;
    single.policy.confirm = true;
    single.bus.garbageIdSkip = 1;
    single.bus.garbageIds = 1;
    auto part = single.run();
    REQUIRE_FALSE(part);
    CHECK(part.error().code == ErrorCode::FlashProtocol);
}

TEST_CASE("A failed ISP re-entry aborts the retry loop", "[identify_retry]") {
    RetryFixture f;
    f.policy.attempts = 5;
    f.bus.garbageIds = 100;
    f.reenterFails = true;
    auto part = f.run();
    REQUIRE_FALSE(part);
    CHECK(part.error().code == ErrorCode::I2cNack);
    CHECK(part.error().message.find("re-entry failed") != std::string::npos);
    CHECK(f.reenters == 1);
}
