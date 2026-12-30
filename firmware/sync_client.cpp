#include "sync_client.h"
#include <utility>
#include <time.h>
#include "env_sensor.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "network_config.h"
#include "firmware_config.h"
#include <mbedtls/sha256.h>
#include <esp_sntp.h>
#include <math.h>

static String digestToHex(const uint8_t digest[32]) {
  char hex[65];
  for (size_t i = 0; i < 32; ++i) {
    snprintf(hex + i * 2, 3, "%02x", digest[i]);
  }
  return String(hex);
}

static bool needsResourceUpdate(bool hasCache, uint32_t installedEpoch, uint32_t remoteEpoch, 
                                uint32_t installedRevision, uint32_t remoteRevision) {
  return !hasCache || installedRevision == 0 || installedEpoch == 0 ||
         remoteEpoch != installedEpoch || remoteRevision > installedRevision;
}

static bool canDownloadWallpaper(int expectedSize) {
  if (expectedSize <= 0) {
    Serial.println("Wallpaper size missing or invalid");
    return false;
  } else if (expectedSize > wallpaperMaxBytes) {
    Serial.println("Wallpaper exceeds size limit");
    return false;
  }

  if (LittleFS.exists(wallpaperTmpPath)) LittleFS.remove(wallpaperTmpPath);
  const size_t total = LittleFS.totalBytes();
  const size_t used = LittleFS.usedBytes();
  if (total == 0 || used > total) {
    Serial.println("Wallpaper storage size invalid");
    return false;
  }
  size_t freeBytes = total - used;
  if (freeBytes < static_cast<size_t>(expectedSize) + wallpaperReserveBytes) {
    Serial.println("Wallpaper storage insufficient");
    return false;
  }
  return true;
}

static bool readHttpToString(HTTPClient& http, String& out, size_t maxBytes,  
                      unsigned long stallTimeoutMs, unsigned long totalTimeoutMs,
                      String* outSha256Hex=nullptr) {
  out = "";
  const int contentLen = http.getSize();
  if (contentLen <= 0) {
    Serial.printf("[http] missing or invalid Content-Length: %d\n", contentLen);
    return false;
  } else {
    if (static_cast<size_t>(contentLen) > maxBytes) {
      Serial.printf("[http] body too large: %d > %u\n", contentLen, static_cast<unsigned>(maxBytes));
      return false;
    }
    WiFiClient* stream = http.getStreamPtr();
    if (!stream) return false;

    uint8_t buf[512];
    int remaining = contentLen;
    size_t totalRead = 0;
    const unsigned long startedAt = millis();
    unsigned long lastProgressAt = startedAt;
    const bool useHash = outSha256Hex != nullptr;
    mbedtls_sha256_context ctx;
    bool ok = true;
    if (useHash){
      mbedtls_sha256_init(&ctx);
      if (mbedtls_sha256_starts(&ctx, 0) != 0) ok = false;
    }

    out.reserve(contentLen);
    while (ok && remaining > 0) {
      const unsigned long now = millis();
      if (now - startedAt >= totalTimeoutMs) {
        Serial.println("[http] body total timeout");
        ok = false;
        break;
      }
      const size_t avail = stream->available();
      if (avail > 0) {
        size_t toRead = avail < sizeof(buf) ? avail : sizeof(buf);
        if (toRead > static_cast<size_t>(remaining)) {
          toRead = static_cast<size_t>(remaining);
        }
        const size_t n = stream->readBytes(buf, toRead);
        if (n > 0) {
          if (totalRead + n > maxBytes) {
            Serial.println("[http] body exceeded maxBytes");
            ok = false;
            break;
          }
          out.concat(reinterpret_cast<const char*>(buf), n);
          if (useHash && mbedtls_sha256_update(&ctx, buf, n) != 0) {
            ok = false;
            break;
          }
          totalRead += n;
          remaining -= static_cast<int>(n);
          lastProgressAt = millis();
        }
      } else {
        if (!http.connected()) break;
        if (now - lastProgressAt >= stallTimeoutMs) {
          Serial.println("[http] body stall timeout");
          ok = false;
          break;
        }
        delay(1);
      }
    }
    if (ok && totalRead != static_cast<size_t>(contentLen)) {
      Serial.printf("[http] incomplete body: %u / %d\n", 
                    static_cast<unsigned>(totalRead), contentLen);
      ok = false;
    } else if (ok && useHash) {
      uint8_t digest[32];
      if (mbedtls_sha256_finish(&ctx, digest) == 0) {
        *outSha256Hex = digestToHex(digest);
      } else {
        ok = false;
      }
    } 
    if (useHash) {
    mbedtls_sha256_free(&ctx);
    }
    return ok;
  }
}

static int readHttpToFile(HTTPClient& http, File& outFile, int expectedSize, 
                      String& outSha256Hex, unsigned long& outHashUs, 
                      unsigned long stallTimeoutMs, unsigned long totalTimeoutMs) {
  if (expectedSize <= 0) {
    return -1;
  }
  WiFiClient* stream = http.getStreamPtr();
  if (!stream) return -1;
  uint8_t buf[512];
  int remaining = expectedSize;
  size_t totalRead = 0;
  const unsigned long startedAt = millis();
  unsigned long lastProgressAt = startedAt;
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  unsigned long hashUs = 0;
  bool ok = true;

  unsigned long h0 = micros();
  if (mbedtls_sha256_starts(&ctx, 0) != 0) ok = false;
  hashUs += micros() - h0;

  while (ok && remaining > 0) {
    const unsigned long now = millis();
    if (now - startedAt >= totalTimeoutMs) {
      Serial.println("[http] file total timeout");
      ok = false;
      break;
    }
    const size_t avail = stream->available();
    if (avail > 0) {
      size_t toRead = avail < sizeof(buf) ? avail : sizeof(buf);
      if (toRead > static_cast<size_t>(remaining)) {
        toRead = static_cast<size_t>(remaining);
      }
      const size_t n = stream->readBytes(buf, toRead);
      if (n > 0) {
        if (outFile.write(buf, n) != n) {
          Serial.println("[http] file write failed");
          ok = false;
          break;
        }
        h0 = micros();
        if (mbedtls_sha256_update(&ctx, buf, n) != 0) {
          ok = false;
          break;
        }
        hashUs += micros() - h0;
        totalRead += n;
        remaining -= static_cast<int>(n);
        lastProgressAt = millis();
      }
    } else {
      if (!http.connected()) break;
      if (now - lastProgressAt >= stallTimeoutMs) {
        Serial.println("[http] file stall timeout");
        ok = false;
        break;
      }
      delay(1);
    }
  }
  if (ok && totalRead != static_cast<size_t>(expectedSize)) {
    Serial.printf("[http] incomplete file: %u / %d\n", 
                  static_cast<unsigned>(totalRead), expectedSize);
    ok = false;
  } else if (ok) {
    uint8_t digest[32];
    h0 = micros();
    if (mbedtls_sha256_finish(&ctx, digest) == 0) {
      hashUs += micros() - h0;
      outSha256Hex = digestToHex(digest);
    } else {
      ok = false;
    }
  } else {
    ok = false;
  }
  mbedtls_sha256_free(&ctx);
  outHashUs = hashUs;
  return ok ? static_cast<int>(totalRead) : -1;
}

static bool fetchManifest(HTTPClient& http, ManifestInfo& out) {
  int code_manifest = 0;
  String manifest;
  bool readOk = false;
  if (http.begin(manifestUrl)) {
    code_manifest = http.GET();
    Serial.print("Get the status code of manifest: ");
    Serial.println(code_manifest);
    if (code_manifest == 200) {
      readOk = readHttpToString(http, manifest, manifestMaxBytes, httpStallTimeoutMs, httpTextTotalTimeoutMs);
    } 
    if (code_manifest < 0) {
      Serial.println(http.errorToString(code_manifest));
    }
    http.end();
  }  
  if (code_manifest == 200 && readOk) {
    JsonDocument manifestDoc;
    const auto err = deserializeJson(manifestDoc, manifest);
    if (err) {
      Serial.println(err.c_str());
      return false;
    } else if (validateManifest(manifestDoc)) {
      out.epoch = manifestDoc["epoch"].as<uint32_t>();
      out.boardRevision = manifestDoc["resources"]["statusBoard"]["revision"].as<uint32_t>();
      out.boardRemotePath = manifestDoc["resources"]["statusBoard"]["path"].as<const char*>();
      out.boardSize = manifestDoc["resources"]["statusBoard"]["size"].as<uint32_t>();
      out.boardSha256 = manifestDoc["resources"]["statusBoard"]["sha256"].as<const char*>();
      out.wallpaperRevision = manifestDoc["resources"]["wallpaper"]["revision"].as<uint32_t>();
      out.wallpaperRemotePath = manifestDoc["resources"]["wallpaper"]["path"].as<const char*>();
      out.wallpaperSize = manifestDoc["resources"]["wallpaper"]["size"].as<uint32_t>();
      out.wallpaperSha256 = manifestDoc["resources"]["wallpaper"]["sha256"].as<const char*>();
      return true;
    } else {
      Serial.println("Invalid manifest doc");
      return false;
    }
  } else {
    return false;
  }
}

static void syncBoard(HTTPClient& http, ManifestInfo& out, SyncResult& result, 
                      bool fsMounted, Preferences& pref, bool prefOpened, PagesData& pages, 
                      bool cacheLoaded, int currentPage, bool coverVisible) {
  PagesData tmpPages;
  String actualSha256;
  const String statusBoardUrl = String(baseUrl) + out.boardRemotePath;
  if (http.begin(statusBoardUrl)) {
    int code_status = http.GET();
    Serial.print("Get the status code of status board: ");
    Serial.println(code_status);
    if (code_status == 200) {
      const int expectedSize = http.getSize();
      if (expectedSize == static_cast<int>(out.boardSize)) {
        String payload;
        bool payloadOk = readHttpToString(http, payload, boardMaxBytes, httpStallTimeoutMs, httpTextTotalTimeoutMs, &actualSha256);
        bool shaOk = payloadOk && (actualSha256 == out.boardSha256);
        if (payloadOk && !shaOk) {
          Serial.println("[sha256] board mismatch");
        }
        bool load = (shaOk && fsMounted) ? loadPayload(tmpPages, payload) : false;
        if (load) {
          bool saveTmp = saveTmpData(payload, boardTmpPath);
          if (saveTmp) {
            bool replace = LittleFS.rename(boardTmpPath, boardPath);
            if (replace) {
              if (prefOpened && pref.putUInt("boardRev", out.boardRevision) == 0) {
                Serial.println("[nvs] Failed to save boardRev");
              }
              if (prefOpened && pref.putUInt("boardEpoch", out.epoch) == 0) {
                Serial.println("[nvs] Failed to save epoch");
              }
              Serial.println("Tmp file replaced successfully. ");
              if (!coverVisible && !cacheLoaded) {
                result.boardShouldRedraw = true;
              } else if (currentPage == todayPage) {
                result.boardShouldRedraw = !sameToday(pages, tmpPages);
              } else if (currentPage == projectPage) {
                result.boardShouldRedraw = !sameProject(pages, tmpPages);
              } else if (currentPage == journalPage) {
                result.boardShouldRedraw = !sameJournal(pages, tmpPages);
              } 
              pages = std::move(tmpPages);
              result.boardUpdated = true;
            } else {
              LittleFS.remove(boardTmpPath);
              result.boardUpdated = false;
              Serial.println("Tmp file replace failed. ");
            }
          } else {
            result.boardUpdated = false;
          }
        } else {
          result.boardUpdated = false;
        }
      } else {
        result.boardUpdated = false;
        Serial.println("Invalid size of tmp file. Skip updating. ");
      }
    }
    http.end();
  }
}

static void syncWallpaper(HTTPClient& http, ManifestInfo& out, SyncResult& result, 
                          bool fsMounted, Preferences& pref, bool prefOpened, 
                          M5Canvas& canvas, bool canvasReady) {
  String actualSha256;
  unsigned long hashUs = 0;
  const String wallpaperUrl = String(baseUrl) + out.wallpaperRemotePath;
  if (http.begin(wallpaperUrl)) {
    int code_wallpaper = http.GET();
    Serial.print("Get the status code of wallpaper: ");
    Serial.println(code_wallpaper);
    if (code_wallpaper == 200) {
      const int expectedSize = http.getSize();
      #if ENABLE_MEM_LOG
        Serial.print("before_wallpaper_tmp: ");
        Serial.println(LittleFS.usedBytes());
      #endif
      if (expectedSize == static_cast<int>(out.wallpaperSize)) {
        if (canDownloadWallpaper(expectedSize) && fsMounted) {
          File tmpPic = LittleFS.open(wallpaperTmpPath, FILE_WRITE);
          if (tmpPic) {
            LOG_MEM("before_jpeg_download");
            int byteWritten = readHttpToFile(http, tmpPic, expectedSize, actualSha256, hashUs, httpStallTimeoutMs, httpFileTotalTimeoutMs);
            LOG_MEM("after_jpeg_download");
            tmpPic.close();
            #if ENABLE_MEM_LOG
              Serial.print("after_wallpaper_tmp: ");
              Serial.println(LittleFS.usedBytes());
            #endif
            if (expectedSize > 0 && byteWritten == expectedSize) {
              #ifdef MBEDTLS_SHA256_ALT
                Serial.printf("[sha256] wallpaper %d B hashed in %lu us (HW accel)\n",
                              expectedSize, hashUs);
              #else
                Serial.printf("[sha256] wallpaper %d B hashed in %lu us (SW)\n",
                              expectedSize, hashUs);
              #endif
              if (actualSha256 != out.wallpaperSha256) {
                Serial.println("[sha256] wallpaper mismatch");
                LittleFS.remove(wallpaperTmpPath);
              } else {
                if (!canvasReady) {
                  LittleFS.remove(wallpaperTmpPath);
                } else {
                  canvas.fillSprite(WHITE);
                  LOG_MEM("before_jpeg_decode");
                  bool decoded = canvas.drawJpgFile(LittleFS, wallpaperTmpPath, 0, 0);
                  LOG_MEM("after_jpeg_decode");
                  if (!decoded) {
                    LittleFS.remove(wallpaperTmpPath);
                    Serial.println("Wallpaper JPEG decode failed. Keeping old wallpaper.");
                  } else {
                    bool replace = LittleFS.rename(wallpaperTmpPath, wallpaperPath);
                    if (replace) {
                      #if ENABLE_MEM_LOG
                        Serial.print("after_wallpaper_replace: ");
                        Serial.println(LittleFS.usedBytes());
                      #endif
                      if (prefOpened && pref.putUInt("wallpaperRev", out.wallpaperRevision) == 0) {
                        Serial.println("[nvs] failed to save wallpaperRev");
                      }
                      if (prefOpened && pref.putUInt("wallpaperEpoch", out.epoch) == 0) {
                        Serial.println("[nvs] failed to save epoch");
                      }
                      Serial.println("Tmp pic replaced successfully. ");
                      result.wallpaperUpdated = true;
                      result.wallpaperReadyInCanvas = true;
                    } else {
                      LittleFS.remove(wallpaperTmpPath);
                      Serial.println("Tmp pic replace failed. ");
                    }
                  }
                }
              }
            } else {
              LittleFS.remove(wallpaperTmpPath);
            }
          }
        }
      } else {
        Serial.println("Invalid size of tmp file. Skip updating. ");
        result.wallpaperUpdated = false;
      }
    }
    http.end();
  }
}

static bool syncRtcFromNtp() {
  const unsigned long waitStart = millis();
  bool synced = false;
  while (millis() - waitStart < ntpWaitTimeoutMs) {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
      synced = true;
      break;
    }
    delay(20);
  }
  if (!synced) {
    Serial.println("[ntp] sync timeout");
    return false;
  }

  time_t now = 0;
  time(&now);
  struct tm timeinfo{};
  localtime_r(&now, &timeinfo);

  RtcDateTime dt{};
  dt.year = static_cast<uint16_t>(timeinfo.tm_year + 1900);
  dt.month = static_cast<uint8_t>(timeinfo.tm_mon + 1);
  dt.day = static_cast<uint8_t>(timeinfo.tm_mday);
  dt.weekday = static_cast<uint8_t>(timeinfo.tm_wday);
  dt.hour = static_cast<uint8_t>(timeinfo.tm_hour);
  dt.minute = static_cast<uint8_t>(timeinfo.tm_min);
  dt.second = static_cast<uint8_t>(timeinfo.tm_sec > 59 ? 59 : timeinfo.tm_sec);

  if (dt.year < 2026 || dt.year > 2099) {
    Serial.printf("[ntp] invalid year: %u\n", dt.year);
    return false;
  }
  if (!writeRtcDateTime(dt)) {
    Serial.println("[ntp] write RX8130CE failed");
    return false;
  }
  Serial.printf("[ntp] synced & wrote RTC: %04u-%02u-%02u %s %02u:%02u:%02u\n", 
                dt.year, dt.month, dt.day, weekdayShortName(dt.weekday), 
                dt.hour, dt.minute, dt.second);
  return true;
}

static WeatherIcon mapWmoToWeatherIcon(int code) {
  if (code == 0) return WeatherIcon::Sunny;
  if (code == 1 || code == 2) return WeatherIcon::Cloudy;
  if (code == 3 || code == 45 || code ==48) return WeatherIcon::Cloudy;
  if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return WeatherIcon::Rain;
  if ((code >= 71 && code <= 77) || (code >= 85 && code <= 86)) return WeatherIcon::Snow;
  if (code >= 95 && code <= 99) return WeatherIcon::Storm;
  return WeatherIcon::Cloudy;
}

static bool readSmallBodyBounded(HTTPClient& http, String& out, size_t maxBytes, unsigned long totalTimeoutMs) {
  out = "";
  const int contentLen = http.getSize();
  if (contentLen > 0 && static_cast<size_t>(contentLen) > maxBytes) {
    Serial.printf("[weather] body too large: %d\n", contentLen);
    return false;
  }
  WiFiClient* stream = http.getStreamPtr();
  if (!stream) return false;

  uint8_t buf[256];
  int remaining = contentLen;
  size_t totalRead = 0;
  const unsigned long startedAt = millis();

  while(true) {
    if (millis() - startedAt >= totalTimeoutMs) {
      Serial.println("[weather] read timeout");
      return false;
    }
    const size_t avail = stream->available();
    if (avail > 0) {
      size_t toRead = avail < sizeof(buf) ? avail : sizeof(buf);
      if (remaining > 0 && toRead > static_cast<size_t>(remaining)) {
        toRead = static_cast<size_t>(remaining);
      }
      const size_t n = stream->readBytes(buf, toRead);
      if (n > 0) {
        if (totalRead + n > maxBytes) {
          Serial.println("[weather] body exceeded limit");
          return false;
        }
        out.concat(reinterpret_cast<const char*>(buf), n);
        totalRead += n;
        if (remaining > 0) {
          remaining -= static_cast<int>(n);
          if (remaining == 0) break;
        }
      }
    } else {
      if (!http.connected()) break;
      delay(1);
    }
  }
  return totalRead > 0 && (contentLen <= 0 || totalRead == static_cast<size_t>(contentLen));
}

static bool fetchOpenMeteoWeather(WeatherData& out) {
  out = WeatherData{};
  if (!weatherEnabled) return false;

  char url[192];
  snprintf(url, sizeof(url), 
  "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&current=temperature_2m,weather_code",
           weatherLat, weatherLon);

  const unsigned long t0 = millis();
  HTTPClient weatherHttp;
  weatherHttp.useHTTP10(true);
  weatherHttp.setConnectTimeout(weatherConnectTimeoutMs);
  weatherHttp.setTimeout(weatherReadTimeoutMs);

  if (!weatherHttp.begin(url)) {
    Serial.println("[weather] http.begin failed");
    return false;
  }
  const int code = weatherHttp.GET();
  String body;
  bool readOk = false;
  if (code == 200) {
    readOk = readSmallBodyBounded(weatherHttp, body, weatherMaxBytes, weatherTotalTimeoutMs);
  }
  weatherHttp.end();

  if (code != 200 || !readOk) {
    Serial.printf("[weather] fetch failed: http=%d readOk=%d (%lu ms)\n", 
                  code, readOk ? 1 : 0, millis() - t0);
    return false;
  }

  JsonDocument doc;
  const auto err = deserializeJson(doc, body);
  if (err) {
    Serial.printf("[weather] json err: %s\n", err.c_str());
    return false;
  }
  JsonObject current = doc["current"];
  if (current.isNull() || !current["temperature_2m"].is<float>() || 
      !current["weather_code"].is<int>())  {
        Serial.println("[weather] missing fields");
        return false;
  }

  const float tempF = current["temperature_2m"].as<float>();
  const int wmo = current["weather_code"].as<int>();
  out.tempC = static_cast<int16_t>(tempF);
  out.wmoCode = wmo;
  out.icon = mapWmoToWeatherIcon(wmo);
  out.valid = true;
  Serial.printf("[weather] ok: T=%.1f->%d C, wmo=%d, icon=%u (%lu ms)\n", 
                tempF, static_cast<int>(out.tempC), wmo, 
                static_cast<unsigned>(out.icon), millis() - t0);
  return true;
}

SyncResult syncFromLan(PagesData& pages, M5Canvas& canvas, bool canvasReady, 
                       Preferences& pref, bool prefOpened, bool fsMounted, 
                       bool cacheLoaded, int currentPage, bool coverVisible) {
  const uint32_t boardRev = prefOpened ? pref.getUInt("boardRev", 0) : 0;
  const uint32_t wallpaperRev = prefOpened ? pref.getUInt("wallpaperRev", 0) : 0;
  const uint32_t boardEpoch = prefOpened ? pref.getUInt("boardEpoch", 0) : 0;
  const uint32_t wallpaperEpoch = prefOpened ? pref.getUInt("wallpaperEpoch", 0) : 0;
  SyncResult result;
  WiFi.mode(WIFI_STA);
  if (useStaticIp) {
    WiFi.config(IPAddress(staticIp[0], staticIp[1], staticIp[2], staticIp[3]),
                IPAddress(staticGateway[0], staticGateway[1], staticGateway[2], staticGateway[3]),
                IPAddress(staticSubnet[0], staticSubnet[1], staticSubnet[2], staticSubnet[3]),
                IPAddress(staticDns[0], staticDns[1], staticDns[2], staticDns[3]),
                IPAddress(staticGateway[0], staticGateway[1], staticGateway[2], staticGateway[3]));
  }
  WiFi.begin(wifiSsid, wifiPassword);
  const unsigned long startWaiting = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startWaiting < wifiTimeoutMs) {
    delay(200);
  }
  #if ENABLE_PERF_LOG
    Serial.printf("[perf] wifi_wait = %lu ms (connected=%d)\n",
                  millis() - startWaiting, WiFi.status() == WL_CONNECTED);
  #endif
  if (WiFi.status() == WL_CONNECTED) {
    result.wifiConnected = true;
    Serial.print("Wi-Fi connected, board IP: ");
    Serial.println(WiFi.localIP());
    sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    configTzTime(tzInfo, ntpServer1, ntpServer2);

    HTTPClient http;
    http.setConnectTimeout(httpConnectTimeoutMs);
    http.setTimeout(httpReadTimeoutMs);

    ManifestInfo manifestInfo;
    if (fetchManifest(http, manifestInfo)) {
      if (needsResourceUpdate(cacheLoaded, boardEpoch, manifestInfo.epoch, boardRev, manifestInfo.boardRevision)) {
        syncBoard(http, manifestInfo, result, fsMounted, pref, prefOpened, 
                  pages, cacheLoaded, currentPage, coverVisible);
      } else if (manifestInfo.boardRevision == boardRev) {
        Serial.printf("Status board revision %u unchanged. Skipping update.\n", boardRev);
        result.boardUpdated = false;
      } else {
        Serial.printf("Ignoring older remote revision of status board %u. Cached revision is %u.\n",
                      manifestInfo.boardRevision, boardRev);
        result.boardUpdated = false;
      }

      if (fsMounted && needsResourceUpdate(LittleFS.exists(wallpaperPath), wallpaperEpoch, manifestInfo.epoch, wallpaperRev, manifestInfo.wallpaperRevision)) {
        syncWallpaper(http, manifestInfo, result, fsMounted, pref, prefOpened, 
                      canvas, canvasReady);
      } else if (manifestInfo.wallpaperRevision == wallpaperRev) {
        result.wallpaperUpdated = false;
        Serial.printf("Wallpaper revision %u unchanged. Skipping update.\n", wallpaperRev);
      } else {
        result.wallpaperUpdated = false;
        Serial.printf("Ignoring older remote revision of wallpaper %u. Cached revision is %u.\n",
                      manifestInfo.wallpaperRevision, wallpaperRev);
      } 
    }
    result.rtcSynced = syncRtcFromNtp();
    fetchOpenMeteoWeather(result.weather);
  } else {
    result.wifiConnected = false;
    Serial.println("Wi-Fi connection timed out");
  }

  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  Serial.printf("[wifi] radio off, mode=%d\n", static_cast<int>(WiFi.getMode()));
  return result;
}