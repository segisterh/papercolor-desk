#pragma once
#include <stddef.h>
#include <stdint.h>

enum class I2cStatus : uint8_t {
    Ok = 0,
    BusError,
    InvalidArg,
};

struct I2cBus
{
    virtual ~I2cBus() = default;
    virtual I2cStatus write(uint8_t addr7, const uint8_t* data, size_t len) = 0;
    virtual I2cStatus read(uint8_t addr7, uint8_t* buf, size_t len) = 0;
    virtual I2cStatus writeReg(uint8_t addr7, uint8_t reg, const uint8_t* data, size_t len) = 0;
    virtual I2cStatus readReg(uint8_t addr7, uint8_t reg, uint8_t* buf, size_t len) = 0;
};

struct IndoorEnv
{
    bool valid = false;
    float tempC = 0.0f;
    float humidity = 0.0f;
};

struct RtcDateTime {
    bool valid = false;
    bool vlf = false;
    uint16_t year = 0;
    uint8_t month = 0;
    uint8_t day = 0;
    uint8_t weekday = 0;
    uint8_t hour = 0;
    uint8_t minute = 0;
    uint8_t second = 0;
};

uint8_t sht40Crc8(const uint8_t* data, size_t len);
bool parseSht40Frame(const uint8_t raw[6], IndoorEnv& out);
bool readIndoorEnv(I2cBus& bus, IndoorEnv& out);
bool readIndoorEnv(IndoorEnv& out);

bool bcdToDec(uint8_t bcd, uint8_t& dec);
bool oneHotToWeekday(uint8_t raw, uint8_t& weekday);
const char* weekdayShortName(uint8_t weekday);
bool decodeRx8130Time(const uint8_t raw[7], RtcDateTime& out);
bool readRtcDateTime(I2cBus& bus, RtcDateTime& out);
bool readRtcDateTime(RtcDateTime& out);

bool encodeRx8130Time(const RtcDateTime& dt, uint8_t raw[7]);
bool writeRtcDateTime(I2cBus& bus, const RtcDateTime& dt);
bool writeRtcDateTime(const RtcDateTime& dt);
