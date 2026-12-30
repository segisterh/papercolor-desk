#include "env_sensor.h"
#include <Arduino.h>
#include <M5Unified.h>

namespace {
    constexpr uint32_t kInI2cFreqHz           = 100000;
    constexpr uint8_t kSht40Addr              = 0x44;
    constexpr uint8_t kSht40CmdHighPrecision  = 0xFD;
    constexpr uint8_t kRx8130Addr             = 0x32;
    constexpr uint8_t kRx8130RegSec           = 0x10;
    constexpr uint8_t kRx8130RegFlag          = 0x1D;
    constexpr uint8_t kRx8130RegCtrl0         = 0x1E;
    constexpr uint8_t kRx8130FlagVlfMask      = 0x02;
    constexpr uint8_t kRx8130FlagReservedMask = 0x40;
    constexpr uint8_t kRx8130Ctrl0StopMask    = 0x40;
    constexpr uint8_t kRx8130Ctrl0TestMask    = 0x80;

    class M5InI2cBus final : public I2cBus {
        public:
            I2cStatus write(uint8_t addr7, const uint8_t* data, size_t len) override {
                if (data == nullptr || len == 0) return I2cStatus::InvalidArg;
                if (!M5.In_I2C.start(addr7, false, kInI2cFreqHz)) {
                    M5.In_I2C.stop();
                    return I2cStatus::BusError;
                }
                const bool writeOk = M5.In_I2C.write(data, len);
                const bool stopOk = M5.In_I2C.stop();
                return (writeOk && stopOk) ? I2cStatus::Ok : I2cStatus::BusError;
            }

            I2cStatus read(uint8_t addr7, uint8_t* buf, size_t len) override {
                if (buf == nullptr || len == 0) return I2cStatus::InvalidArg;
                if (!M5.In_I2C.start(addr7, true, kInI2cFreqHz)) {
                    M5.In_I2C.stop();
                    return I2cStatus::BusError;
                }
                const bool readOk = M5.In_I2C.read(buf, len, true);
                const bool stopOk = M5.In_I2C.stop();
                return (readOk && stopOk) ? I2cStatus::Ok : I2cStatus::BusError;
            }

            I2cStatus writeReg(uint8_t addr7, uint8_t reg, const uint8_t* data, size_t len) override {
                if (data == nullptr || len == 0) return I2cStatus::InvalidArg;
                return M5.In_I2C.writeRegister(addr7, reg, data, len, kInI2cFreqHz)
                        ? I2cStatus::Ok 
                        : I2cStatus::BusError;
            }

            I2cStatus readReg(uint8_t addr7, uint8_t reg, uint8_t* buf, size_t len) override {
                if (buf == nullptr || len == 0) return I2cStatus::InvalidArg;
                return M5.In_I2C.readRegister(addr7, reg, buf, len, kInI2cFreqHz)
                        ? I2cStatus::Ok
                        : I2cStatus::BusError;
            }
    };

    M5InI2cBus& defaultBus() {
        static M5InI2cBus bus;
        return bus;
    }
}

uint8_t sht40Crc8(const uint8_t* data, size_t len) {
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 0x80U) {
                crc = static_cast<uint8_t>((crc << 1) ^ 0x31U);
            } else {
                crc = static_cast<uint8_t>(crc << 1);
            }
        }
    }
    return crc;
}

bool parseSht40Frame(const uint8_t raw[6], IndoorEnv& out) {
    out = IndoorEnv{};
    if (raw == nullptr) return false;
    if (sht40Crc8(&raw[0], 2) != raw[2]) return false;
    if (sht40Crc8(&raw[3], 2) != raw[5]) return false;

    const uint16_t rawT = static_cast<uint16_t>((static_cast<uint16_t>(raw[0]) << 8) | raw[1]);
    const uint16_t rawRh = static_cast<uint16_t>((static_cast<uint16_t>(raw[3]) << 8) | raw[4]);

    float rh = -6.0f + 125.0f * (static_cast<float>(rawRh) / 65535.0f);
    if (rh < 0.0f) rh = 0.0f;
    if (rh > 100.0f) rh = 100.0f;

    out.tempC = -45.0f + 175.0f * (static_cast<float>(rawT) / 65535.0f);
    out.humidity = rh;
    out.valid = true;
    return true;
}

bool readIndoorEnv(I2cBus& bus, IndoorEnv& out) {
    out = IndoorEnv{};
    const uint8_t cmd = kSht40CmdHighPrecision;
    if (bus.write(kSht40Addr, &cmd, 1) != I2cStatus::Ok) {
        return false;
    }
    delay(10);

    uint8_t raw[6] = {0};
    if (bus.read(kSht40Addr, raw, sizeof(raw)) != I2cStatus::Ok) {
        return false;
    }
    return parseSht40Frame(raw, out);
}

bool bcdToDec(uint8_t bcd, uint8_t& dec) {
    const uint8_t hi = static_cast<uint8_t>((bcd >> 4) & 0x0FU);
    const uint8_t lo = static_cast<uint8_t>(bcd & 0x0FU);
    if (hi > 9 || lo > 9) return false;
    dec = static_cast<uint8_t>(hi * 10U + lo);
    return true;
}

bool oneHotToWeekday(uint8_t raw, uint8_t& weekday) {
    const uint8_t mask = static_cast<uint8_t>(raw & 0x7FU);
    if (mask == 0 || (mask & static_cast<uint8_t>(mask - 1U)) != 0) return false;
    for (uint8_t i = 0; i < 7; ++i) {
        if (mask == static_cast<uint8_t>(1U << i)) {
            weekday = i;
            return true;
        }
    }
    return false;
}

const char* weekdayShortName(uint8_t weekday) {
    static constexpr const char* kNames[7] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };
    return (weekday <= 6) ? kNames[weekday] : "---";
}

bool decodeRx8130Time(const uint8_t raw[7], RtcDateTime& out) {
    if (raw == nullptr) return false;
    uint8_t sec = 0, min = 0, hour = 0, wday = 0, day = 0, month = 0, year = 0;
    if (!bcdToDec(static_cast<uint8_t>(raw[0] & 0x7FU), sec) || sec > 59) return false;
    if (!bcdToDec(static_cast<uint8_t>(raw[1] & 0x7FU), min) || min > 59) return false;
    if (!bcdToDec(static_cast<uint8_t>(raw[2] & 0x3FU), hour) || hour > 23) return false;
    if (!oneHotToWeekday(raw[3], wday)) return false;
    if (!bcdToDec(static_cast<uint8_t>(raw[4] & 0x3FU), day) || day < 1 || day > 31) return false;
    if (!bcdToDec(static_cast<uint8_t>(raw[5] & 0x1FU), month) || month < 1 || month > 12) return false;
    if (!bcdToDec(raw[6], year) || year > 99) return false;

    out.year = static_cast<uint16_t>(2000U + year);
    out.month = month;
    out.day = day;
    out.weekday = wday;
    out.hour = hour;
    out.minute = min;
    out.second = sec;
    return true;
}

bool readRtcDateTime(I2cBus& bus, RtcDateTime& out) {
    out = RtcDateTime{};
    uint8_t flag = 0;
    if (bus.readReg(kRx8130Addr, kRx8130RegFlag, &flag, 1) != I2cStatus::Ok) {
        return false;
    }
    out.vlf = (flag & kRx8130FlagVlfMask) != 0;

    uint8_t raw[7] = {0};
    if (bus.readReg(kRx8130Addr, kRx8130RegSec, raw, sizeof(raw)) != I2cStatus::Ok) {
        return false;
    }
    const bool decoded = decodeRx8130Time(raw, out);
    out.valid = (!out.vlf && decoded);
    return true;
}

bool decToBcd(uint8_t dec, uint8_t& bcd) {
    if (dec > 99) return false;
    bcd = static_cast<uint8_t>(((dec / 10U) << 4) | (dec % 10U));
    return true;
}

uint8_t weekdayToOneHot(uint8_t weekday) {
    return (weekday <= 6) ? static_cast<uint8_t>(1U << weekday) : 0;
}

bool encodeRx8130Time(const RtcDateTime& dt, uint8_t raw[7]) {
    if (raw == nullptr) return false;
    if (dt.year < 2000 || dt.year > 2099) return false;
    if (dt.month < 1 || dt.month > 12) return false;
    if (dt.day < 1 || dt.day > 31) return false;
    if (dt.weekday > 6 || dt.hour > 23 || dt.minute > 59 || dt.second > 59) return false;

    uint8_t bSec = 0, bMin = 0, bHr = 0, bDay = 0, bMon = 0, bYr = 0;
    if (!decToBcd(dt.second, bSec)) return false;
    if (!decToBcd(dt.minute, bMin)) return false;
    if (!decToBcd(dt.hour, bHr)) return false;
    if (!decToBcd(dt.day, bDay)) return false;
    if (!decToBcd(dt.month, bMon)) return false;
    if (!decToBcd(static_cast<uint8_t>(dt.year - 2000U), bYr)) return false;

    raw[0] = bSec;
    raw[1] = bMin;
    raw[2] = bHr;
    raw[3] = weekdayToOneHot(dt.weekday);
    raw[4] = bDay;
    raw[5] = bMon;
    raw[6] = bYr;
    return true;
}

bool writeRtcDateTime(I2cBus& bus, const RtcDateTime& dt) {
    uint8_t raw[7] = {0};
    if (!encodeRx8130Time(dt, raw))return false;

    uint8_t ctrl0 = 0;
    if (bus.readReg(kRx8130Addr, kRx8130RegCtrl0, &ctrl0, 1) != I2cStatus::Ok) {
        return false;
    }
    const uint8_t ctrlSafe = static_cast<uint8_t>(ctrl0 & ~kRx8130Ctrl0TestMask);
    const uint8_t ctrlStop = static_cast<uint8_t>(ctrlSafe | kRx8130Ctrl0StopMask);
    const uint8_t ctrlRun  = static_cast<uint8_t>(ctrlSafe & ~kRx8130Ctrl0StopMask);

    if (bus.writeReg(kRx8130Addr, kRx8130RegCtrl0, &ctrlStop, 1) != I2cStatus::Ok) {
        return false;
    }

    const bool writeOk = (bus.writeReg(kRx8130Addr, kRx8130RegSec, raw, sizeof(raw)) == I2cStatus::Ok);
    const bool resumeOk = (bus.writeReg(kRx8130Addr, kRx8130RegCtrl0, &ctrlRun, 1) == I2cStatus::Ok);
    if (!writeOk || !resumeOk) return false;

    uint8_t flag = 0;
    if (bus.readReg(kRx8130Addr, kRx8130RegFlag, &flag, 1) != I2cStatus::Ok) return false;
    flag = static_cast<uint8_t>(flag & ~(kRx8130FlagVlfMask | kRx8130FlagReservedMask));
    return bus.writeReg(kRx8130Addr, kRx8130RegFlag, &flag, 1) == I2cStatus::Ok;
}

bool readIndoorEnv(IndoorEnv& out) {
    return readIndoorEnv(defaultBus(), out);
}

bool readRtcDateTime(RtcDateTime& out) {
    return readRtcDateTime(defaultBus(), out);
}

bool writeRtcDateTime(const RtcDateTime& dt) {
    return writeRtcDateTime(defaultBus(), dt);
}