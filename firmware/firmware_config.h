#pragma once
#include <stdint.h>

#define ENABLE_PERF_LOG 0
#define ENABLE_MEM_LOG 0
#define ENABLE_LA_PROBE 0

#if ENABLE_MEM_LOG
  void logMemory(const char* stage);
  #define LOG_MEM(stage) logMemory(stage)
#else
  #define LOG_MEM(stage) ((void)0)
#endif

const int downButtonPin = 9;
const int upButtonPin = 10;
// const int topButtonPin = 1;

const unsigned long debounceMs = 10;
const unsigned long doubleClickMs = 300;
const unsigned long longPressedMs = 600;

constexpr int todayPage = 1;
constexpr int projectPage = 3;
constexpr int journalPage = 2;
constexpr int coverPage = 4;

constexpr char wallpaperPath[] = "/wallpaper.jpg";
constexpr char boardPath[] = "/status-board.json";
constexpr char boardTmpPath[] = "/status-board.tmp";
constexpr char wallpaperTmpPath[] = "/wallpaper.tmp";

constexpr unsigned long wifiTimeoutMs = 6000UL;
constexpr unsigned long httpConnectTimeoutMs = 3000;
constexpr unsigned long httpReadTimeoutMs = 3000;
constexpr unsigned long manifestMaxBytes = 4 * 1024;
constexpr unsigned long boardMaxBytes = 32 * 1024;
constexpr unsigned long wallpaperMaxBytes = 128 * 1024;
constexpr unsigned long wallpaperReserveBytes = 8 * 1024;
constexpr unsigned long httpStallTimeoutMs = 3000UL;
constexpr unsigned long httpTextTotalTimeoutMs = 8000UL;
constexpr unsigned long httpFileTotalTimeoutMs = 15000UL;
constexpr unsigned long idleShutdownMs = 10UL * 60UL * 1000UL; // 15UL * 1000UL
constexpr unsigned long ntpWaitTimeoutMs = 1500UL;
constexpr unsigned long weatherConnectTimeoutMs = 1500;
constexpr unsigned long weatherReadTimeoutMs = 2000;
constexpr unsigned long weatherTotalTimeoutMs = 2500UL;
constexpr unsigned long weatherMaxBytes = 2048;

constexpr uint32_t kTodayHdrSnapMagic = 0x48445253UL; // "HDRS"
constexpr uint16_t kTodayHdrSnapVersion = 2;

struct TodayHeaderSnapV2 {
  uint32_t magic = kTodayHdrSnapMagic;
  uint16_t version = kTodayHdrSnapVersion;
  uint8_t rtcValid = 0;
  uint8_t indoorValid = 0;
  uint16_t year = 0;
  uint8_t month = 0;
  uint8_t day = 0;
  uint8_t weekday = 0;
  int16_t indoorTempC = 0;
  uint8_t weatherValid = 0;
  uint8_t weatherIcon = 0;
  int16_t outdoorTempC = 0;
};

constexpr uint32_t kWeatherCacheMagic = 0x57544843UL; // "WTHC"
constexpr uint16_t kWeatherCacheVersion = 1;

struct WeatherCacheV1 {
  uint32_t magic = kWeatherCacheMagic;
  uint16_t version = kWeatherCacheVersion;
  uint8_t icon = 0;
  uint8_t reserved = 0;
  uint32_t yyyymmdd = 0;
  int16_t tempC = 0;
};