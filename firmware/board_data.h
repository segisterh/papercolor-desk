#pragma once
#include <Arduino.h>
#include <vector>
#include <ArduinoJson.h>
#include <LittleFS.h>

struct TaskItem {
  String task; 
  bool done;
};

enum class ProjectProgress {
  Todo, 
  Doing, 
  Checking, 
  Done
};

struct ProjectItem {
  String title;
  ProjectProgress progress;
  String nextAction;
  String notes;
  std::vector<TaskItem> subTasks; 
};

struct JournalItem {
  String catalogue; 
  String text; 
};

struct PagesData {
  std::vector<TaskItem> todayPage;
  std::vector<ProjectItem> projectPage;
  std::vector<JournalItem> journalPage;
};

bool validateManifest(const JsonDocument& doc);
bool saveTmpData(const String& payload, const char* path);
bool loadPages(PagesData& page, const char* path);
bool loadPayload(PagesData& page, const String& payload);

bool sameToday(const PagesData& previous, const PagesData& incoming);
bool sameProject(const PagesData& previous, const PagesData& incoming);
bool sameJournal(const PagesData& previous, const PagesData& incoming);