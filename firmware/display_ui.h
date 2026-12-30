#pragma once
#include <LittleFS.h>
#include <M5Unified.h>
#include <vector>
#include "board_data.h"
#include "firmware_config.h"
#include "weather_icons.h"

struct TodayHeaderData {
    bool rtcValid = false;
    uint16_t year = 0;
    uint8_t month = 0;
    uint8_t day = 0;
    uint8_t weekday = 0;
    bool indoorValid = false;
    int16_t indoorTempC = 0;
    bool weatherValid = false;
    int16_t outdoorTempC = 0;
    WeatherIcon weatherIcon = WeatherIcon::Cloudy;
};

void TodayPage(M5Canvas& canvas, const std::vector<TaskItem>& itemList, const TodayHeaderData& header);
void ProjectPage(M5Canvas& canvas, const std::vector<ProjectItem>& itemList);
void JournalPage(M5Canvas& canvas, const std::vector<JournalItem>& itemList);
void DrawTips(M5Canvas& canvas);
bool CoverPage(M5Canvas& canvas, const char* pic_path);
bool drawPage(M5Canvas& canvas, bool canvasReady, const PagesData& pages, int targetPage, 
              const TodayHeaderData& todayHeader);