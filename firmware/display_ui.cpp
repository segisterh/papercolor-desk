#include "display_ui.h"

namespace {
  size_t nextUtf8CharLen(const char* s, size_t remaining) {
    if (s == nullptr || remaining == 0) return 0;

    const uint8_t b = static_cast<uint8_t>(s[0]);
    size_t expected = 1;
    if ((b & 0x80) == 0x00) {
      expected = 1;
    } else if ((b & 0xE0) == 0xC0) {
      expected = 2;
    } else if ((b & 0xF0) == 0xE0) {
      expected = 3;
    } else if ((b & 0xF8) == 0xF0) {
      expected = 4;
    } else {
      return 1;
    }

    if (expected > remaining) return 1;

    for (size_t i = 1; i < expected; ++i) {
      if ((static_cast<uint8_t>(s[i]) & 0xC0) != 0x80) {
        return 1;
      }
    }
    return expected;
  }

  void popLastUtf8Char(String& s) {
    size_t len = s.length();
    if (len == 0) return;

    size_t idx = len - 1;
    while (idx > 0 && (static_cast<uint8_t>(s[idx]) & 0xC0) == 0x80) {
      --idx;
    }
    s.remove(idx);
  }

  void truncateWithEllipsis(M5Canvas& canvas, String& line, int maxWidth) {
    static constexpr char kEllipsis[] = "...";
    while (line.length() > 0 && canvas.textWidth(line + kEllipsis) > maxWidth) {
      popLastUtf8Char(line);
    }
    if (canvas.textWidth(line + kEllipsis) <= maxWidth) {
      line += kEllipsis;
    }
  }

  int drawWrappedText(M5Canvas& canvas, const String& text, 
                      int x, int y, int maxWidth, int maxLines, int lineHeight) {
    if (maxLines <= 0 || maxWidth <= 0 || text.length() == 0) return 0;

    const char* raw = text.c_str();
    const size_t totallen = text.length();
    size_t pos = 0;
    int lineIdx = 0;

    String currentLine;
    currentLine.reserve(64);

    while (pos < totallen) {
      if (raw[pos] == '\r' || raw[pos] == '\n') {
        if (raw[pos] == '\r' && pos + 1 < totallen && raw[pos + 1] == '\n') {
          pos += 2;
        } else {
          pos += 1;
        }

        const bool hasMore = (pos < totallen);
        if (lineIdx == maxLines - 1 && hasMore) {
          truncateWithEllipsis(canvas, currentLine, maxWidth);
          canvas.drawString(currentLine, x, y + lineIdx * lineHeight);
          return lineIdx + 1;
        }

        canvas.drawString(currentLine, x, y + lineIdx * lineHeight);
        currentLine = "";
        ++lineIdx;
        if (lineIdx >= maxLines) return lineIdx;
        continue;
      }

      const size_t charLen = nextUtf8CharLen(raw + pos, totallen - pos);
      if (charLen == 0) break;

      char chBuf[5] = {0};
      memcpy(chBuf, raw + pos, charLen);
      String candidate = currentLine + chBuf;

      if (canvas.textWidth(candidate) <= maxWidth) {
        currentLine = candidate;
        pos += charLen;
        continue;
      }

      if (currentLine.length() == 0) {
        currentLine = candidate;
        pos += charLen;
      }

      if (lineIdx == maxLines - 1) {
        if (pos < totallen) {
          truncateWithEllipsis(canvas, currentLine, maxWidth);
        }
        canvas.drawString(currentLine, x, y + lineIdx * lineHeight);
        return lineIdx + 1;
      }

      canvas.drawString(currentLine, x, y + lineIdx * lineHeight);
      currentLine = "";
      ++lineIdx;
    }

    if (currentLine.length() > 0 && lineIdx < maxLines) {
      canvas.drawString(currentLine, x, y + lineIdx * lineHeight);
      ++lineIdx;
    }
    return lineIdx;
  }
}

void TodayPage(M5Canvas& canvas, const std::vector<TaskItem>& itemList, const TodayHeaderData& header) {
  #if ENABLE_PERF_LOG
    const unsigned long t0 = micros();
  #endif
  canvas.fillSprite(WHITE);

  canvas.setTextColor(BLACK);
  canvas.setTextDatum(top_left);
  const auto* originalFont = canvas.getFont();

  static constexpr const char* kWeekdays[7] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
  };
  char md[8];
  const char* wkStr = "---";
  if (header.rtcValid && header.weekday <= 6) {
    snprintf(md, sizeof(md), "%02u/%02u", header.month, header.day);
    wkStr = kWeekdays[header.weekday];
  } else {
    snprintf(md, sizeof(md), "--/--");
  }
  canvas.setFont(originalFont);
  canvas.setTextSize(4);
  canvas.drawString(md, 22, 42);
  canvas.drawString(wkStr, 148, 42);

  char outBuf[16];
  if (header.weatherValid) {
    snprintf(outBuf, sizeof(outBuf), "Out %d°C", static_cast<int>(header.outdoorTempC));
  } else {
    snprintf(outBuf, sizeof(outBuf), "Out --°C");
  }
  char inBuf[16];
  if (header.indoorValid) {
    snprintf(inBuf, sizeof(inBuf), "In %d°C", static_cast<int>(header.indoorTempC));
  } else {
    snprintf(inBuf, sizeof(inBuf), "In --°C");
  }
  canvas.setFont(&fonts::efontCN_24);
  canvas.setTextSize(1);
  const int outX = 378 - canvas.textWidth(outBuf);
  const int inX = 378 - canvas.textWidth(inBuf);
  canvas.drawString(outBuf, outX, 26);
  canvas.drawString(inBuf, inX, 58);

  if (header.weatherValid) {
    const int tx = std::min(outX, inX);
    constexpr int leftEdge = 222;
    const int gapW = tx - 6 - leftEdge;
    const int iconScale = (gapW >= 50) ? 3 : 2;
    const int iconSize = kWeatherIconSize * iconScale;
    const int iconX = leftEdge + (gapW - iconSize) / 2;
    const int iconY = 54 - iconSize / 2;
    drawWeatherIcon(canvas, header.weatherIcon, iconX, iconY, iconScale);
  }

  canvas.fillRect(20, 98, canvas.width() - 40, 3, BLUE);
  
  canvas.setFont(originalFont);
  canvas.setTextSize(3);
  canvas.fillRect(40, 120, 100, 35, GREEN);
  canvas.drawString("TODO:", 48, 128);

  canvas.setFont(&fonts::efontCN_24);
  canvas.setTextSize(1);

  constexpr int lineHeight = 32;
  constexpr int itemGap = 16;
  constexpr int textX = 66;
  const int maxWidth = canvas.width() - textX - 40;
  const int bottomLimit = canvas.height() - 40;

  int y = 180; 
  for (const TaskItem& item : itemList) {
    const int remainLines = (bottomLimit - y) / lineHeight;
    if (remainLines <= 0) break;

    if (item.done == false) {
      canvas.drawRect(40, y + 4, 16, 16, BLACK);
    } else {
      canvas.fillRect(40, y + 4, 16, 16, BLACK);
    }
    
    const int maxLines = remainLines;
    const int drawn = drawWrappedText(canvas, item.task, textX, y, maxWidth, maxLines, 
                                      lineHeight);
    y += std::max(1, drawn) * lineHeight + itemGap;
  }

  canvas.setFont(originalFont);
  canvas.setTextSize(1);
  const char* page = "1 / 3";
  const int page_width = canvas.textWidth(page);
  const int page_x = (canvas.width() - page_width) / 2;
  canvas.drawString(page, page_x, canvas.height() - 30);

  #if ENABLE_PERF_LOG
    const unsigned long t1 = micros();
  #endif
  canvas.pushSprite(0, 0);
  #if ENABLE_PERF_LOG
    const unsigned long t2 = micros();
    Serial.printf("[perf] Today draw=%lu us, push=%lu us\n", t1 - t0, t2 - t1);
  #endif
}

void ProjectPage(M5Canvas& canvas, const std::vector<ProjectItem>& itemList) {
  #if ENABLE_PERF_LOG
    const unsigned long t0 = micros();
  #endif
  canvas.fillSprite(WHITE);

  canvas.setTextColor(BLACK);
  canvas.setTextDatum(top_left);

  const auto* originalFont = canvas.getFont();
  canvas.setFont(&fonts::efontCN_24);
  canvas.setTextSize(1);
  const char* title = "当前项目：";
  const int title_width = canvas.textWidth(title);
  canvas.drawString(title, (canvas.width() - title_width) / 2, 40);

  constexpr int lineHeight = 32;
  constexpr int blockGap = 14;
  constexpr int rightMargin = 40;
  const int bottomLimit = canvas.height() - 40;

  int y = 110;
  for (const ProjectItem& item : itemList) {
    if (y + lineHeight + 40 > bottomLimit) break;

    drawWrappedText(canvas, item.title, 40, y, canvas.width() - 40 - rightMargin, 1, 
                    lineHeight);
    y += 40;

    const int progress_length = canvas.width() - 100;
    switch (item.progress) {
      case ProjectProgress::Todo:
        canvas.drawRect((canvas.width() - progress_length) / 2, y, progress_length, 30, GREEN);
        break;
      case ProjectProgress::Doing:
        canvas.drawRect((canvas.width() - progress_length) / 2, y, progress_length, 30, GREEN);
        canvas.fillRect((canvas.width() - progress_length) / 2, y, progress_length / 3, 30, GREEN);
        break;
      case ProjectProgress::Checking:
        canvas.drawRect((canvas.width() - progress_length) / 2, y, progress_length, 30, GREEN);
        canvas.fillRect((canvas.width() - progress_length) / 2, y, progress_length * 2/3, 30, GREEN);
        break;
      case ProjectProgress::Done:
        canvas.fillRect((canvas.width() - progress_length) / 2, y, progress_length, 30, GREEN);
        break;
    }
    y += 30 + blockGap;
    if (y + lineHeight <= bottomLimit) {
      canvas.drawString("下一步：", 50, y);
      const int nextX = 50 + canvas.textWidth("下一步：");
      const int maxLines = (bottomLimit - y) / lineHeight;
      const int drawn = drawWrappedText(canvas, item.nextAction, nextX, y, 
                                        canvas.width() - nextX - rightMargin, 
                                        maxLines, lineHeight);
      y += std::max(1, drawn) * lineHeight + blockGap;
    }

    if (!item.subTasks.empty() && y + lineHeight <= bottomLimit) {
      canvas.drawString("子任务：", 50, y);
      y += lineHeight + 6;
      for (const TaskItem& line : item.subTasks) {
        const int remainLines = (bottomLimit - y) / lineHeight;
        if (remainLines <= 0) break;
        if (line.done == false) {
          canvas.drawRect(60, y + 4, 16, 16, BLACK);
        } else {
          canvas.fillRect(60, y + 4, 16, 16, BLACK);
        }
        const int maxLines = remainLines;
        const int drawn = drawWrappedText(canvas, line.task, 86, y, canvas.width() - 86 - rightMargin, maxLines, 
                                          lineHeight);
        y += std::max(1, drawn) * lineHeight + 10;
      }
      y += blockGap;
    }

    if (item.notes.length() > 0 && y + lineHeight * 2 <= bottomLimit) {
      canvas.drawString("备注：", 50, y);
      y += lineHeight + 6;
      const int maxLines = (bottomLimit - y) / lineHeight;
      const int drawn = drawWrappedText(canvas, item.notes, 60, y, 
                                        canvas.width() - 60 - rightMargin, maxLines, lineHeight);
      y += std::max(1, drawn) * lineHeight + blockGap;
    }
    y += blockGap;
  }

  canvas.setFont(originalFont);
  canvas.setTextSize(1);
  const char* page = "3 / 3";
  const int page_width = canvas.textWidth(page);
  const int page_x = (canvas.width() - page_width) / 2;
  canvas.drawString(page, page_x, canvas.height() - 30);

  #if ENABLE_PERF_LOG
    const unsigned long t1 = micros();
  #endif
  canvas.pushSprite(0, 0);
  #if ENABLE_PERF_LOG
    const unsigned long t2 = micros();
    Serial.printf("[perf] Project draw=%lu us, push=%lu us\n", t1 - t0, t2 - t1);
  #endif
}

void JournalPage(M5Canvas& canvas, const std::vector<JournalItem>& itemList) {
  #if ENABLE_PERF_LOG
    const unsigned long t0 = micros();
  #endif
  canvas.fillSprite(WHITE);

  canvas.setTextColor(BLACK);
  canvas.setTextDatum(top_left);
  const auto* originalFont = canvas.getFont();
  canvas.setFont(&fonts::efontCN_24);
  canvas.setTextSize(1);

  constexpr int marginX = 32;
  constexpr int titleStep = 36;
  constexpr int lineHeight = 32;
  constexpr int itemGap = 20;
  const int maxWidth = canvas.width() - marginX * 2;
  const int bottomLimit = canvas.height() - 40;

  int y = 40; 
  for (const JournalItem& item : itemList) {
    if (y + titleStep + lineHeight > bottomLimit) break;

    const int catalogue_width = canvas.textWidth(item.catalogue);
    const bool singleLineFits = (item.catalogue.indexOf('\r') < 0) &&
                                (item.catalogue.indexOf('\n') < 0) &&
                                (catalogue_width <= maxWidth);
    if (singleLineFits) {
      const int titleX = (canvas.width() - catalogue_width) / 2;
      canvas.drawString(item.catalogue, titleX, y);
    } else {
      drawWrappedText(canvas, item.catalogue, marginX, y, maxWidth, 1, lineHeight);
    }
    y += titleStep;

    const int maxLines = (bottomLimit - y) / lineHeight;
    const int drawnLines = drawWrappedText(canvas, item.text, marginX, y, maxWidth, 
                                           maxLines, lineHeight);
    y += drawnLines * lineHeight + itemGap;
  }

  canvas.setFont(originalFont);
  canvas.setTextSize(1);
  const char* page = "2 / 3";
  const int page_width = canvas.textWidth(page);
  const int page_x = (canvas.width() - page_width) / 2;
  canvas.drawString(page, page_x, canvas.height() - 30);

  #if ENABLE_PERF_LOG
    const unsigned long t1 = micros();
  #endif
  canvas.pushSprite(0, 0);
  #if ENABLE_PERF_LOG
    const unsigned long t2 = micros();
    Serial.printf("[perf] Journal draw=%lu us, push=%lu us\n", t1 - t0, t2 - t1);
  #endif
}

void DrawTips(M5Canvas& canvas) {
  constexpr int boxWidth = 288;
  constexpr int boxHeight = 112;
  const int boxX = (canvas.width() - boxWidth) / 2;
  const int boxY = (canvas.height() - boxHeight) / 2;
  constexpr int borderThickness = 2;
  constexpr int refreshPadding = 4;
  constexpr int bottomPadding = 20;
  const int refreshX = boxX - refreshPadding;
  const int refreshY = boxY - refreshPadding;
  const int refreshWidth = boxWidth + 2 * refreshPadding;
  const int refreshHeight = boxHeight + refreshPadding + bottomPadding;

  canvas.fillRect(refreshX, refreshY, refreshWidth, refreshHeight, WHITE);
  canvas.fillRect(boxX, boxY, boxWidth, boxHeight, BLACK);
  canvas.fillRect(boxX + borderThickness, boxY + borderThickness,
                  boxWidth - 2 * borderThickness, boxHeight - 2 * borderThickness, WHITE);
  canvas.setTextColor(BLACK);
  canvas.setTextDatum(top_left);
  canvas.setTextSize(2);
  const auto* originalFont = canvas.getFont();
  canvas.setFont(nullptr);
  const char* message = "No data available.";
  const int textX = boxX + (boxWidth - canvas.textWidth(message)) / 2;
  const int textY = boxY + (boxHeight - canvas.fontHeight()) / 2;
  canvas.drawString(message, textX, textY);

  M5.Display.setClipRect(refreshX, refreshY, refreshWidth, refreshHeight);
  canvas.pushSprite(0, 0);
  M5.Display.clearClipRect();
  canvas.setFont(originalFont);
  canvas.setTextSize(1);
}

bool CoverPage(M5Canvas& canvas, const char* pic_path) {
  #if ENABLE_PERF_LOG
    const unsigned long t0 = micros();
  #endif
  canvas.fillSprite(WHITE);
  if (!canvas.drawJpgFile(LittleFS, pic_path, 0, 0)) {
    Serial.println("Cover image load failed");
    return false;
  }
  #if ENABLE_PERF_LOG
    const unsigned long t1 = micros();
  #endif
  canvas.pushSprite(0, 0);
  #if ENABLE_PERF_LOG
    const unsigned long t2 = micros();
    Serial.printf("[perf] Cover draw=%lu us, push=%lu us\n", t1 - t0, t2 - t1);
    #endif
  return true;
}

bool drawPage(M5Canvas& canvas, bool canvasReady, const PagesData& pages, int targetPage, const TodayHeaderData& todayHeader) {
  if (!canvasReady) return false;
  switch (targetPage) {
    case todayPage:
      TodayPage(canvas, pages.todayPage, todayHeader);
      return true;
    case projectPage:
      ProjectPage(canvas, pages.projectPage);
      return true;
    case journalPage:
      JournalPage(canvas, pages.journalPage);
      return true;
    case coverPage:
      return CoverPage(canvas, wallpaperPath);
  }
  return false;
}
