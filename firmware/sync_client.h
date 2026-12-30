#pragma once
#include <stdint.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <M5Unified.h>
#include "board_data.h"
#include "weather_icons.h"

struct ManifestInfo {
  uint32_t epoch = 0;
  uint32_t boardSize = 0;
  uint32_t boardRevision = 0;
  String boardRemotePath;
  String boardSha256;
  uint32_t wallpaperSize = 0;
  uint32_t wallpaperRevision = 0;
  String wallpaperRemotePath;
  String wallpaperSha256;
};

struct WeatherData {
  bool valid = false;
  int16_t tempC = 0;
  WeatherIcon icon = WeatherIcon::Cloudy;
  int wmoCode = -1;
};

struct SyncResult {
  bool wifiConnected = false;
  bool boardUpdated = false;
  bool boardShouldRedraw = false;
  bool wallpaperUpdated = false;
  bool wallpaperReadyInCanvas = false;
  bool rtcSynced = false;
  WeatherData weather{};
};

SyncResult syncFromLan(PagesData& pages, 
                       M5Canvas& canvas,
                       bool canvasReady, 
                       Preferences& pref, 
                       bool prefOpened, 
                       bool fsMounted, 
                       bool cacheLoaded, 
                       int currentPage, 
                       bool coverVisible);