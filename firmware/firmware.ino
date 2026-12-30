#include <LittleFS.h>
#include <M5Unified.h>
#include <Preferences.h>
#include "firmware_config.h"
#include "input_button.h"
#include "power_pm1.h"
#include "sync_client.h"
#include "board_data.h"
#include "display_ui.h"
#include "env_sensor.h"
#include <math.h>

#if ENABLE_MEM_LOG
  #include <esp_heap_caps.h>
#endif

#if ENABLE_LA_PROBE
  #include <soc/gpio_reg.h>
  constexpr int kProbeDrawnPin = 4;
  constexpr int kProbeBusyPin = 5;
  constexpr int kPanelBusyPin = 11;
  void IRAM_ATTR onPanelBusyChange() {
    if ((REG_READ(GPIO_IN_REG) >> kPanelBusyPin) & 1U) {
      REG_WRITE(GPIO_OUT_W1TS_REG, 1UL << kProbeBusyPin);
    } else {
      REG_WRITE(GPIO_OUT_W1TC_REG, 1UL << kProbeBusyPin);
    }
  }
#endif

Preferences defaultPref;
bool prefOpened = false;
bool fsMounted = false;
bool canvasReady = false;
bool hasUsableData = false;
int currentPage = coverPage;
BootDiagnostics bootDiag{};

M5Canvas canvas(&M5.Display);
PagesData pages;
ButtonState downButtonState;
ButtonState upButtonState;
unsigned long lastActivityMs = 0;

IndoorEnv latestEnv{};
RtcDateTime latestRtc{};
WeatherData latestWeather{};
TodayHeaderData buildTodayHeader(const RtcDateTime& rtc, const IndoorEnv& env,
                                 const WeatherData& weather) {
  TodayHeaderData h{};
  if (rtc.valid) {
    h.rtcValid = true;
    h.year = rtc.year;
    h.month = rtc.month;
    h.day = rtc.day;
    h.weekday = rtc.weekday;
  }
  if (env.valid) {
    h.indoorValid = true;
    h.indoorTempC = static_cast<int16_t>(lroundf(env.tempC));
  }
  if (weather.valid) {
    h.weatherValid = true;
    h.outdoorTempC = weather.tempC;
    h.weatherIcon = weather.icon;
  }
  return h;
}

TodayHeaderSnapV2 makeTodayHeaderSnap(const TodayHeaderData& h) {
  TodayHeaderSnapV2 s{};
  s.rtcValid = h.rtcValid ? 1 : 0;
  s.indoorValid = h.indoorValid ? 1 : 0;
  s.year = h.year;
  s.month = h.month;
  s.day = h.day;
  s.weekday = h.weekday;
  s.indoorTempC = h.indoorTempC;
  s.weatherValid = h.weatherValid ? 1 : 0;
  s.weatherIcon = h.weatherValid ? static_cast<uint8_t>(h.weatherIcon) : 0;
  s.outdoorTempC = h.weatherValid ? h.outdoorTempC : 0;
  return s;
}

bool sameTodayHeaderSnap(const TodayHeaderSnapV2& a, const TodayHeaderSnapV2& b) {
  return a.rtcValid == b.rtcValid && a.indoorValid == b.indoorValid &&
         a.year == b.year && a.month == b.month && a.day == b.day &&
         a.weekday == b.weekday && a.indoorTempC == b.indoorTempC && 
         a.weatherValid == b.weatherValid && a.weatherIcon == b.weatherIcon
         && a.outdoorTempC == b.outdoorTempC;
}

bool loadTodayHeaderSnap(Preferences& pref, bool opened, TodayHeaderSnapV2& out) {
  if (!opened) return false;
  if (pref.getBytesLength("hdrSnap") != sizeof(TodayHeaderSnapV2)) return false;
  if (pref.getBytes("hdrSnap", &out, sizeof(TodayHeaderSnapV2)) != sizeof(TodayHeaderSnapV2)) return false;
  return out.magic == kTodayHdrSnapMagic && out.version == kTodayHdrSnapVersion;
}

void saveTodayHeaderSnap(Preferences& pref, bool opened, const TodayHeaderData& h) {
  if (!opened) return;
  const TodayHeaderSnapV2 snap = makeTodayHeaderSnap(h);
  if (pref.putBytes("hdrSnap", &snap, sizeof(snap)) != sizeof(snap)) {
    Serial.println("[nvs] Failed to save hdrSnap");
  }
}

uint32_t latestWeatherYyyymmdd = 0;

uint32_t makeYyyymmdd(const RtcDateTime& rtc) {
  return static_cast<uint32_t>(rtc.year) * 10000UL +
         static_cast<uint32_t>(rtc.month) * 100UL +
         static_cast<uint32_t>(rtc.day);
}

bool loadDailyWeatherCache(Preferences& pref, bool opened, uint32_t todayYyyymmdd, WeatherData& out) {
  out = WeatherData{};
  if (!opened || todayYyyymmdd == 0) return false;
  if (pref.getBytesLength("wthCache") != sizeof(WeatherCacheV1)) return false;
  WeatherCacheV1 c{};
  if (pref.getBytes("wthCache", &c, sizeof(c)) != sizeof(c)) return false;
  if (c.magic != kWeatherCacheMagic || c.version != kWeatherCacheVersion) return false;
  if (c.yyyymmdd != todayYyyymmdd || c.icon >= kWeatherIconCount) return false;

  out.valid = true;
  out.tempC = c.tempC;
  out.icon = static_cast<WeatherIcon>(c.icon);
  return true;
}

void saveDailyWeatherCache(Preferences& pref, bool opened, uint32_t todayYyyymmdd, const WeatherData& w) {
  if (!opened || todayYyyymmdd == 0 || !w.valid) return;
  WeatherCacheV1 c{};
  c.yyyymmdd = todayYyyymmdd;
  c.tempC = w.tempC;
  c.icon = static_cast<uint8_t>(w.icon);
  if (pref.putBytes("wthCache", &c, sizeof(c)) != sizeof(c)) {
    Serial.println("[nvs] Failed to save wthCache");
  }
}

bool hasPendingPage = false;
int targetPage = coverPage;
int stepPage(int basePage, int delta, bool hasCover) {
  const int pageCount = hasCover ? 4 : 3;
  const int idx = ((basePage - 1) + delta) % pageCount;
  return (idx < 0 ? idx + pageCount : idx) + 1;
}

#if ENABLE_PERF_LOG
  bool trackingBusy = false;
  unsigned long pushStartedAtMs = 0;
#endif

void setup() {
  Serial.begin(115200);
  #if ENABLE_PERF_LOG
    const unsigned long bootStartMs = millis();
  #endif
  prefOpened = defaultPref.begin("paperColor", false);
  bool restoredPage = false;

  if (prefOpened) {
    const int readPage = defaultPref.getInt("lastPage", 0);
    if (readPage >= todayPage && readPage <= coverPage) {
      currentPage = readPage;
      restoredPage = true;
    }
  } else {
    Serial.println("Preferences open failed. ");
  }

  auto cfg = M5.config();
  cfg.clear_display = false;
  M5.begin(cfg);

  #if ENABLE_LA_PROBE
    pinMode(kProbeDrawnPin, OUTPUT);
    digitalWrite(kProbeDrawnPin, LOW);
    pinMode(kProbeBusyPin, OUTPUT);
    onPanelBusyChange();
    attachInterrupt(digitalPinToInterrupt(kPanelBusyPin), onPanelBusyChange, CHANGE);
  #endif

  bootDiag = initAndLogPowerDiagnostics();

  initButton(downButtonPin, downButtonState);
  initButton(upButtonPin, upButtonState);
 
  // M5.Display.setEpdMode(epd_mode_t::epd_quality);
  M5.Display.setEpdMode(epd_mode_t::epd_fastest);
  const int canvas_width = M5.Display.width();
  const int canvas_height = M5.Display.height();

  LOG_MEM("before_canvas");
  canvasReady = (canvas.createSprite(canvas_width, canvas_height) != nullptr);
  if (!canvasReady) {
    Serial.println("[ui] canvas.createSprite failed");
  }
  LOG_MEM("after_canvas");

  fsMounted = LittleFS.begin(false);
  if (fsMounted) {
    Serial.println("LittleFS mounted");
    if (LittleFS.exists(boardTmpPath)) LittleFS.remove(boardTmpPath);
    if (LittleFS.exists(wallpaperTmpPath)) LittleFS.remove(wallpaperTmpPath);
    #if ENABLE_MEM_LOG
      logMemory("after_fs_mount");
      Serial.print(" [storage] flash_total = ");
      Serial.println(ESP.getFlashChipSize());

      Serial.print(" [mem] psram_total = ");
      Serial.println(ESP.getPsramSize());

      const size_t fsTotal = LittleFS.totalBytes();
      const size_t fsUsed = LittleFS.usedBytes();
      Serial.print("[storage] littlefs_total = ");
      Serial.println(fsTotal);
      Serial.print("littlefs_used = ");
      Serial.println(fsUsed);
      Serial.print("littlefs_free = ");
      Serial.println(fsTotal - fsUsed);
    #endif
  } else {
    Serial.println("LittleFS mount failed");
  }

  LOG_MEM("before_local_json");
  bool cacheLoaded = fsMounted ? loadPages(pages, boardPath) : false;
  LOG_MEM("after_local_json");
  hasUsableData = cacheLoaded;

  if (restoredPage && currentPage == coverPage && (!fsMounted || !LittleFS.exists(wallpaperPath))) {
    restoredPage = false;
  }
  bool coverVisible = restoredPage && currentPage == coverPage;

  if (readIndoorEnv(latestEnv)) {
    Serial.printf("[env] SHT40 ok: T=%.2f C, RH=%.1f%%\n", 
                  latestEnv.tempC, latestEnv.humidity);
  } else {
    Serial.println("[env] SHT40 read failed");
  }

  if (readRtcDateTime(latestRtc)) {
    Serial.printf("[rtc] read ok: vlf=%d valid=%d %04u-%02u-%02u %s %02u:%02u:%02u\n", 
                  latestRtc.vlf ? 1 : 0, latestRtc.valid ? 1 : 0, 
                  latestRtc.year, latestRtc.month, latestRtc.day, weekdayShortName(latestRtc.weekday), 
                  latestRtc.hour, latestRtc.minute, latestRtc.second);
  } else {
    Serial.println("[rtc] read failed (I2C error)");
  }

  const SyncResult syncResult = syncFromLan(pages, canvas, canvasReady, defaultPref, prefOpened, fsMounted, 
                                            cacheLoaded, currentPage, coverVisible);
  
  if (syncResult.rtcSynced) {
    if (readRtcDateTime(latestRtc)) {
      Serial.printf("[rtc] after sync: vlf=%d valid=%d %04u-%02u-%02u %s %02u:%02u:%02u\n",
                    latestRtc.vlf ? 1 : 0, latestRtc.valid ? 1 : 0,
                    latestRtc.year, latestRtc.month, latestRtc.day, weekdayShortName(latestRtc.weekday),
                    latestRtc.hour, latestRtc.minute, latestRtc.second);
    } else {
      Serial.println("[rtc] read-back after sync failed");
    }
  }

  const uint32_t todayYmd = latestRtc.valid ? makeYyyymmdd(latestRtc) : 0;
  if (syncResult.weather.valid) {
    latestWeather = syncResult.weather;
    latestWeatherYyyymmdd = todayYmd;
    if (todayYmd != 0) {
      saveDailyWeatherCache(defaultPref, prefOpened, todayYmd, latestWeather);
    }
  } else if (todayYmd != 0 && loadDailyWeatherCache(defaultPref, prefOpened, todayYmd, latestWeather)) {
    latestWeatherYyyymmdd = todayYmd;
    Serial.printf("[weather] loaded daily cache: %lu, T=%d C, icon=%u\n",
                  static_cast<unsigned long>(todayYmd),
                  static_cast<int>(latestWeather.tempC),
                  static_cast<unsigned>(latestWeather.icon));
  } else {
    latestWeather = WeatherData{};
    latestWeatherYyyymmdd = 0;
  }

  if (syncResult.boardUpdated) {
    hasUsableData = true;
  }
  const TodayHeaderData todayHeader = buildTodayHeader(latestRtc, latestEnv, latestWeather);
  if (restoredPage) {
    if (coverVisible && syncResult.wallpaperReadyInCanvas && canvasReady) {
      canvas.pushSprite(0, 0);
    } else {
      bool todayHeaderChanged = false;
      if (currentPage == todayPage) {
        TodayHeaderSnapV2 savedSnap{};
        const bool hasSnap = loadTodayHeaderSnap(defaultPref, prefOpened, savedSnap);
        todayHeaderChanged = !hasSnap || !sameTodayHeaderSnap(savedSnap, makeTodayHeaderSnap(todayHeader));
        if (!syncResult.boardShouldRedraw && !todayHeaderChanged) {
          Serial.println("[ui] today header unchanged, skip redraw");
        }
      }
      if (syncResult.boardShouldRedraw || todayHeaderChanged) {
        if (drawPage(canvas, canvasReady, pages, currentPage, todayHeader) && currentPage == todayPage) {
          saveTodayHeaderSnap(defaultPref, prefOpened, todayHeader);
        }
      }
    }
  } else {
    coverVisible = false;
    bool pageDrawn = false;
    if (fsMounted && LittleFS.exists(wallpaperPath) && canvasReady) {
      coverVisible = drawPage(canvas, canvasReady, pages, coverPage, todayHeader);
      if (coverVisible) {
        pageDrawn = true;
        currentPage = coverPage;
      } else {
        LittleFS.remove(wallpaperPath);
        Serial.println("[ui] Corrupt cover removed; will repair on next sync.");
      }
    }
    if (!coverVisible) {
      currentPage = todayPage;
      if (hasUsableData) {
        pageDrawn = drawPage(canvas, canvasReady, pages, currentPage, todayHeader);
        if (pageDrawn) saveTodayHeaderSnap(defaultPref, prefOpened, todayHeader);
      }
    }
    if (pageDrawn && prefOpened) {
      defaultPref.putInt("lastPage", currentPage);
    }
  }
  if (!hasUsableData && !coverVisible) {
    DrawTips(canvas); 
    if (prefOpened) {
      defaultPref.putInt("lastPage", 0);
    }
  }
  lastActivityMs = millis();
  targetPage = currentPage;
  #if ENABLE_PERF_LOG
    Serial.printf(" [perf] setup_done = %lu ms\n", millis() - bootStartMs);
  #endif
}

void loop() {
  unsigned long nowTime = millis();
  if (M5.Display.displayBusy()) {
    lastActivityMs = nowTime;
  }
  if (bootDiag.pm1Ready && (nowTime - lastActivityMs >= idleShutdownMs)) {
    bool usbPresent = false;
    if (!readUsbPowerPresent(usbPresent) || usbPresent) {
      Serial.println("[power] idle check: usb=1 or I2C err, skip shutdown");
      lastActivityMs = nowTime;
    } else {
      Serial.println("[power] idle timeout on battery, shutting down...");
      Serial.flush();
      requestSystemShutdown();
      lastActivityMs = nowTime;
    }
  }
  if (!hasUsableData) {delay(10); return;}
  #if ENABLE_PERF_LOG
    if (trackingBusy && !M5.Display.displayBusy()) {
      Serial.printf("[perf] t=%lu busy_done = %lu ms \n", nowTime, millis() - pushStartedAtMs);
      trackingBusy = false;
    }
  #endif

  const ButtonEvent upEvent = updateButton(upButtonPin, upButtonState, nowTime);
  const ButtonEvent downEvent = updateButton(downButtonPin, downButtonState, nowTime);
  
  const int basePage = hasPendingPage ? targetPage : currentPage;
  bool gotNav = false;
  int nextTarget = basePage;

  if (upEvent != ButtonEvent::None || downEvent != ButtonEvent::None) {
    lastActivityMs = nowTime;
    const bool coverAvailable = fsMounted && LittleFS.exists(wallpaperPath);

    if (upEvent == ButtonEvent::SingleClick) {
      nextTarget = stepPage(basePage, -1, coverAvailable);
      gotNav = true;
    } else if (downEvent == ButtonEvent::SingleClick) {
      nextTarget = stepPage(basePage, +1, coverAvailable);
      gotNav = true;
    } else if (upEvent == ButtonEvent::DoubleClick) {
      nextTarget = stepPage(basePage, -2, coverAvailable);
      gotNav = true;
    } else if (downEvent == ButtonEvent::DoubleClick) {
      nextTarget = stepPage(basePage, +2, coverAvailable);
      gotNav = true;
    } else if (upEvent == ButtonEvent::LongPress || downEvent == ButtonEvent::LongPress) {
      if (coverAvailable) {
        nextTarget = coverPage;
        gotNav = true;
      } 
    }
  }

  if (gotNav) {
    targetPage = nextTarget;
    hasPendingPage = targetPage != currentPage;
    #if ENABLE_PERF_LOG
      Serial.printf("[nav] t=%lu base=%d -> target=%d pending=%d busy=%d\n", 
                    nowTime, basePage, targetPage, hasPendingPage ? 1 : 0, 
                  M5.Display.displayBusy() ? 1 : 0);
    #endif
  }

  if (!hasPendingPage || M5.Display.displayBusy()) {
    delay(10);
    return;
  }
  hasPendingPage = false;
  int nextPage = targetPage;

  #if ENABLE_PERF_LOG
    const unsigned long startedAt = millis();
    Serial.printf("[r2] t=%lu commit cur=%d->next=%d busy_before=%d\n", 
                  startedAt, currentPage, nextPage, M5.Display.displayBusy() ? 1 : 0);
  #endif
  #if ENABLE_LA_PROBE
    digitalWrite(kProbeDrawnPin, HIGH);
  #endif
  if (nextPage == todayPage) {
    readIndoorEnv(latestEnv);
    readRtcDateTime(latestRtc);
    Serial.printf("[env] refresh Today: T=%.2f °C(valid=%d) rtcValid=%d\n", 
                  latestEnv.tempC, latestEnv.valid ? 1 : 0, latestRtc.valid ? 1 : 0);
    if (latestWeather.valid && latestWeatherYyyymmdd != 0 &&
        (!latestRtc.valid || makeYyyymmdd(latestRtc) != latestWeatherYyyymmdd)) {
      latestWeather = WeatherData{};
      latestWeatherYyyymmdd = 0;
    }
  }
  TodayHeaderData loopHeader = buildTodayHeader(latestRtc, latestEnv, latestWeather);
  bool drawn = drawPage(canvas, canvasReady, pages, nextPage, loopHeader);
  if (!drawn && nextPage == coverPage) {
    if (fsMounted && LittleFS.exists(wallpaperPath) && canvasReady) {
      LittleFS.remove(wallpaperPath);
      Serial.println("[ui] Corrupt cover removed; will repair on next sync.");
    }
    nextPage = todayPage;
    if (nextPage != currentPage) {
      readIndoorEnv(latestEnv);
      readRtcDateTime(latestRtc);
      loopHeader = buildTodayHeader(latestRtc, latestEnv, latestWeather);
      drawn = drawPage(canvas, canvasReady, pages, nextPage, loopHeader);
    }
  }
  #if ENABLE_LA_PROBE
    digitalWrite(kProbeDrawnPin, LOW);
  #endif
  #if ENABLE_PERF_LOG
  Serial.printf("[r2] t=%lu draw_ret=%d page=%d wall=%lu ms busy_after=%d\n", 
                millis(), drawn ? 1 : 0, nextPage, millis() - startedAt, 
                M5.Display.displayBusy() ? 1 : 0);
  #endif
  if (drawn) {
    #if ENABLE_PERF_LOG
      pushStartedAtMs = startedAt;
      trackingBusy = true;
    #endif
    currentPage = nextPage;
    if (currentPage == todayPage) {
      saveTodayHeaderSnap(defaultPref, prefOpened, loopHeader);
    }
    if (prefOpened) {
      defaultPref.putInt("lastPage", currentPage);
    }
  }
  targetPage = currentPage;
}

#if ENABLE_MEM_LOG
  void logMemory(const char* stage) {
    Serial.print(" [mem] ");
    Serial.println(stage);

    Serial.print(" heap_free = ");
    Serial.println(ESP.getFreeHeap());
    Serial.print("heap_internal_8bit = ");
    Serial.println(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    Serial.print("heap_max_malloc = ");
    Serial.println(ESP.getMaxAllocHeap());
    Serial.print(" heap_min = ");
    Serial.println(ESP.getMinFreeHeap());

    Serial.print(" psram_free = ");
    Serial.println(ESP.getFreePsram());
    Serial.print(" psram_min = ");
    Serial.println(ESP.getMinFreePsram());
  }
#endif