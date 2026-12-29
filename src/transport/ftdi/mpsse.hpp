#pragma once

#include <cstdint>
#include <vector>

// MPSSE I2C building blocks shared by the D2XX and libftdi backends.
// AD0=SCL, AD1=SDA output, AD2=SDA input, AD4 held low. Only commands that the
// FT2232D supports (two-phase clocking).
namespace mstar::ftdi::mpsse {

// Holds between released-SDA and the next clock. Without them this FT2232D board
// samples SDA before it has risen: false ACKs and EF 7F 7F IDs.
constexpr int kSettleGpioWrites = 20;
constexpr uint8_t kSendImmediate = 0x87;

inline void gpio(std::vector<uint8_t>& command, uint8_t value, uint8_t direction, int count = 1) {
    for (int i = 0; i < count; ++i)
        command.insert(command.end(), {0x80, value, direction});
}

/// START, or repeated START when the bus is already owned.
inline void appendStart(std::vector<uint8_t>& command) {
    // Raise SDA with SCL low first, including before a repeated START.
    gpio(command, 0, 0x11);
    gpio(command, 2, 0x13);
    gpio(command, 3, 0x13, 10);
    gpio(command, 1, 0x13, 20);
    gpio(command, 0, 0x13);
}

inline void appendStop(std::vector<uint8_t>& command) {
    gpio(command, 0, 0x11); // lower SCL before driving SDA
    for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{3}})
        gpio(command, value, 0x13, 10);
    gpio(command, 3, 0x10); // release SCL/SDA, retain AD4 low
}

/// Clocks out one byte and samples the ACK slot: queues one reply byte whose
/// bit 0 is set for a NACK.
inline void appendWriteByte(std::vector<uint8_t>& command, uint8_t value) {
    command.insert(command.end(), {0x80, 2, 0x13, 0x13, 7, value});
    // Keep the last data bit stable as SCL falls, then release SDA and let
    // it settle before sampling the slave ACK on AD2.
    gpio(command, (value & 1) ? 2 : 0, 0x13, kSettleGpioWrites);
    gpio(command, 0, 0x11, kSettleGpioWrites);
    command.insert(command.end(), {0x22, 0});
}

/// Clocks in one byte (one reply byte), then drives ACK, or NACK for the last.
inline void appendReadByte(std::vector<uint8_t>& command, bool last) {
    command.insert(command.end(), {
        0x80, 0, 0x11, 0x22, 7,
        0x80, 0, static_cast<uint8_t>(last ? 0x11 : 0x13),
        0x13, 0, static_cast<uint8_t>(last ? 0xFF : 0),
        0x80, 0, 0x11});
    // Hold SCL low after releasing the master ACK before the next byte.
    gpio(command, 0, 0x11, kSettleGpioWrites);
}

} // namespace mstar::ftdi::mpsse
