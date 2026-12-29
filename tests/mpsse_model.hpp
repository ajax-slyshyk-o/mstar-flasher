#pragma once

#include <cstdint>
#include <deque>
#include <vector>

#include <catch2/catch_test_macros.hpp>

namespace mstar::test {
// Interprets the MPSSE command streams of both backends: decodes I2C START/STOP
// and bytes, supplies ACK samples and read data, and models the slow SDA release
// seen on the real board.
struct MpsseModel {
    std::deque<uint8_t> replies;
    std::deque<uint8_t> ackScript; // default ACK; bit 0 is the sampled SDA
    std::deque<uint8_t> readData;
    std::vector<uint8_t> transmitted;
    std::vector<bool> masterNacks;
    std::vector<std::vector<uint8_t>> transactions; // bytes after each START
    std::vector<char> events;
    unsigned starts = 0, stops = 0;
    unsigned releasedGpioWrites = 0;
    uint8_t pins = 3, directions = 0x10;

    void gpio(uint8_t value, uint8_t direction) {
        // Pin states while SDA is released reflect the external pull-up.
        const auto next = static_cast<uint8_t>((value & direction) | (~direction & 3));
        if ((pins & 1) && (next & 1)) {
            if ((pins & 2) && !(next & 2)) {
                ++starts;
                events.push_back('S');
                transactions.emplace_back();
            }
            if (!(pins & 2) && (next & 2)) {
                ++stops;
                events.push_back('P');
            }
        }
        pins = next;
        directions = direction;
        if (!(next & 1) && !(direction & 2)) ++releasedGpioWrites;
        else releasedGpioWrites = 0;
        CHECK((direction & 4) == 0); // AD2 must remain input
        CHECK((direction & 0x10) != 0);
        CHECK((value & 0x10) == 0);
    }

    void interpret(const std::vector<uint8_t>& command) {
        for (std::size_t i = 0; i < command.size();) {
            const auto opcode = command[i++];
            switch (opcode) {
            case 0x80: {
                REQUIRE(i + 2 <= command.size());
                const auto value = command[i++], direction = command[i++];
                gpio(value, direction);
                break;
            }
            case 0x13: {
                REQUIRE(i + 2 <= command.size());
                const auto bits = command[i++] + 1;
                const auto value = command[i++];
                releasedGpioWrites = 0;
                REQUIRE((pins & 1) == 0); // all clock commands start/end low
                if (bits == 8) {
                    REQUIRE((directions & 2) != 0);
                    transmitted.push_back(value);
                    REQUIRE_FALSE(transactions.empty());
                    transactions.back().push_back(value);
                    events.push_back('W');
                    pins = static_cast<uint8_t>((value & 1) ? 2 : 0);
                } else {
                    REQUIRE(bits == 1);
                    const bool nack = (value & 0x80) != 0;
                    masterNacks.push_back(nack);
                    if (nack) CHECK((directions & 2) == 0); // release, never drive NACK high
                    else CHECK((directions & 2) != 0);
                    pins = nack ? 2 : 0;
                }
                break;
            }
            case 0x22: {
                REQUIRE(i < command.size());
                const auto bits = command[i++] + 1;
                REQUIRE((pins & 1) == 0);
                REQUIRE((directions & 2) == 0); // release SDA for ACK and data
                if (bits == 1) {
                    const auto ack = ackScript.empty() ? uint8_t{0} : ackScript.front();
                    if (!ackScript.empty()) ackScript.pop_front();
                    // Model the observed slow SDA release: sampling too soon
                    // masks NACKs as ACKs. This regresses the former bytewise
                    // implementation's false ACK at the unused address 0x7f.
                    replies.push_back(releasedGpioWrites >= 20 ? ack : 0);
                } else {
                    REQUIRE(bits == 8);
                    REQUIRE_FALSE(readData.empty());
                    // Back-to-back bytes need settling after master ACK.
                    replies.push_back(releasedGpioWrites >= 20 ? readData.front() : 0x7F);
                    readData.pop_front();
                    events.push_back('R');
                }
                releasedGpioWrites = 0;
                pins = 2; // SCL low, released SDA
                break;
            }
            case 0x85: case 0x87: case 0x8B: case 0x8D: case 0x97:
                break; // loopback off, send immediate, H-series modes
            case 0x86: // clock divisor
                REQUIRE(i + 2 <= command.size());
                i += 2;
                break;
            case 0xAA: case 0xAB: // deliberately invalid: used to synchronize
                replies.push_back(0xFA);
                replies.push_back(opcode);
                break;
            default:
                FAIL("Unexpected/unsupported MPSSE opcode " << unsigned(opcode));
            }
        }
    }
};
} // namespace mstar::test
