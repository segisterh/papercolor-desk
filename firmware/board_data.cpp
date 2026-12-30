#include "board_data.h"
#include <utility>
#include "firmware_config.h"
#include <cstring>

void loadPage(const JsonDocument& doc, PagesData& page) {
  std::vector<TaskItem> todayPage;
  for (size_t i = 0; i < doc["today"].size(); ++i) {
    TaskItem taskItem;
    const auto item = doc["today"][i];
    taskItem.task = String(item["task"] | "");
    taskItem.done = item["done"] | false;
    todayPage.push_back(std::move(taskItem));
  }
  page.todayPage = std::move(todayPage);

  std::vector<ProjectItem> projectPage;
  for (size_t j = 0; j < doc["project"].size(); ++j) {
    ProjectItem projectItem;
    const auto item = doc["project"][j];
    projectItem.title = String(item["title"] | "");
    const String progress = item["progress"] | String("");
    if (progress == "Todo") {
      projectItem.progress = ProjectProgress::Todo;
    } else if (progress == "Doing") {
      projectItem.progress = ProjectProgress::Doing;
    } else if (progress == "Checking") {
      projectItem.progress = ProjectProgress::Checking;
    } else if (progress == "Done") {
      projectItem.progress = ProjectProgress::Done;
    } else {
      Serial.println("Invalid project progress");
      projectItem.progress = ProjectProgress::Todo;
    }
    projectItem.nextAction = String(item["nextAction"] | "");
    projectItem.notes = item["notes"] | String("");
    const auto subTasks = item["subTasks"].as<JsonArrayConst>();
    if (subTasks) {
      for (size_t m = 0; m < subTasks.size(); ++m) {
        TaskItem taskItem;
        const auto tItem = subTasks[m];
        taskItem.task = String(tItem["task"] | "");
        taskItem.done = tItem["done"] | false;
        projectItem.subTasks.push_back(std::move(taskItem));
      }
    } else {
      projectItem.subTasks = {};
    }
    projectPage.push_back(std::move(projectItem));
  }
  page.projectPage = std::move(projectPage);

  std::vector<JournalItem> journalPage;
  for (size_t k = 0; k < doc["journal"].size(); ++k) {
    JournalItem journalItem;
    const auto item = doc["journal"][k];
    journalItem.catalogue = String(item["catalogue"] | "");
    journalItem.text = String(item["text"] | "");
    journalPage.push_back(std::move(journalItem));
  }
  page.journalPage = std::move(journalPage);
}

bool saveTmpData(const String& payload, const char* path) {
  File file = LittleFS.open(path, "w");
  if (!file) {
    Serial.println("Failed to open the file for writing. ");
    return false;
  }
  const size_t bytesWritten = file.print(payload);
  file.close();
  if (bytesWritten == payload.length()) {
    return true;
  } else {
    Serial.println("Write failed. ");
    LittleFS.remove(path);
    return false;
  }
}

static bool isValidSha256Hex(const char* s) {
  if (!s || strlen(s) != 64) return false;
  for (size_t i = 0; i < 64; ++i) {
    const char c = s[i];
    const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!isHex) return false;
  }
  return true;
}

bool validateManifest(const JsonDocument& doc) {
  if (!doc["epoch"].is<uint32_t>() || doc["epoch"].as<uint32_t>() < 1) {
    Serial.println("Invalid epoch");
    return false;
  }
  const JsonObjectConst resources = doc["resources"].as<JsonObjectConst>();
  constexpr const char* requiredResources[] = {"statusBoard", "wallpaper"};
  uint32_t maxBytes = 0;

  for (const char* name : requiredResources) {
    if (strcmp(name, "statusBoard") == 0) {
      maxBytes = boardMaxBytes;
    } else {
      maxBytes = wallpaperMaxBytes;
    }
    const JsonObjectConst resource = resources[name].as<JsonObjectConst>();
    if (resource.isNull()) {
      Serial.printf("Missing or invalid manifest resource: %s\n", name);
      return false;
    }

    if (!resource["revision"].is<uint32_t>() || resource["revision"].as<uint32_t>() == 0) {
      Serial.printf("Invalid revision for %s\n", name);
      return false;
    }

    const char* path = resource["path"].as<const char*>();
    if (!path || path[0] != '/' || path[1] == '\0') {
      Serial.printf("Invalid path for %s\n", name);
      return false;
    }

    if (!resource["size"].is<uint32_t>() || 
        resource["size"].as<uint32_t>() < 1 || 
        resource["size"].as<uint32_t>() > maxBytes) {
      Serial.printf("Invalid size for %s\n", name);
      return false;
    }

    const char* sha256 = resource["sha256"].as<const char*>();
    if (!isValidSha256Hex(sha256)) {
      Serial.printf("Invalid sha256 for %s\n", name);
      return false;
    }
  }

  return true;
}

bool validateStatusDocument(const JsonDocument& doc) {
  if (!doc["today"].is<JsonArrayConst>()) {
    Serial.println("Invalid today data. Expected an array.");
    return false;
  } else if (!doc["project"].is<JsonArrayConst>()) {
    Serial.println("Invalid project data. Expected an array.");
    return false;
  } else if (!doc["journal"].is<JsonArrayConst>()) {
    Serial.println("Invalid journal data. Expected an array.");
    return false;
  } else {
    for (size_t i = 0; i < doc["today"].size(); ++i) {
      if (!doc["today"][i].is<JsonObjectConst>()) {
        Serial.println("Invalid today data. Expected a Json object. ");
        return false;
      } else if (!doc["today"][i]["task"].is<const char*>()) {
        Serial.println("Invalid task data. Expected a char.");
        return false;
      } else if (!doc["today"][i]["done"].is<bool>()) {
        Serial.println("Invalid status data. Expected a bool.");
        return false;
      }
    }
    for (size_t j = 0;j < doc["project"].size(); ++j) {
      if (!doc["project"][j].is<JsonObjectConst>()) {
        Serial.println("Invalid project data. Expected a Json object.");
        return false;
      } else if (!doc["project"][j]["title"].is<const char*>()) {
        Serial.println("Invalid title data. Expected a char.");
        return false;
      } else if (!doc["project"][j]["nextAction"].is<const char*>()) {
        Serial.println("Invalid nextAction data. Expected a char.");
        return false;
      } else if (!doc["project"][j]["progress"].is<const char*>()) {
        Serial.println("Invalid progress data. Expected a char. ");
        return false;
      } else if (doc["project"][j]["progress"] != "Todo" && 
                 doc["project"][j]["progress"] != "Doing" &&
                 doc["project"][j]["progress"] != "Checking" &&
                 doc["project"][j]["progress"] != "Done") {
        Serial.println("Invalid progress data. Expected one of status word.");
        return false;
      } else if (!doc["project"][j]["notes"].isNull() && !doc["project"][j]["notes"].is<const char*>()) {
        Serial.println("Invalid note data. Expected a char.");
        return false;
      } else if (!doc["project"][j]["subTasks"].isNull() && !doc["project"][j]["subTasks"].is<JsonArrayConst>()) {
        Serial.println("Invalid subtasks data. Expected an array.");
        return false;
      } else {
        for (size_t m = 0; m < doc["project"][j]["subTasks"].size(); ++m) {
          const auto subTask = doc["project"][j]["subTasks"][m];
          if (!subTask.is<JsonObjectConst>()) {
            Serial.println("Invalid subtask data. Expected a Json object.");
            return false;
          } else if (!subTask["task"].is<const char*>()) {
            Serial.println("Invalid task data for subtask. Expected a char.");
            return false;
          } else if (!subTask["done"].is<bool>()) {
            Serial.println("Invalid bool data for subtask. Expected a bool.");
            return false;
          }
        }
      }
    }
    for (size_t k = 0; k < doc["journal"].size(); ++k) {
      if (!doc["journal"][k].is<JsonObjectConst>()) {
        Serial.println("Invalid journal data.Expected a Json object.");
        return false;
      } else if(!doc["journal"][k]["catalogue"].is<const char*>()) {
        Serial.println("Invalid catalogue data. Expected a char.");
        return false;
      } else if (!doc["journal"][k]["text"].is<const char*>()) {
        Serial.println("Invalid text data. Expected a char.");
        return false;
      }
    }
    return true; 
  }
}

bool loadPayload(PagesData& page, const String& payload) {
  if (payload.isEmpty()) {
    Serial.println("Failed to read payload. ");
    return false;
  }

  JsonDocument doc;
  const auto err = deserializeJson(doc, payload);
  if (err) {
    Serial.println(err.c_str());
    return false;
  }

  if (!validateStatusDocument(doc)) {
    return false;
  }

  loadPage(doc, page);
  return true;
}

bool loadPages(PagesData& page, const char* path) {
  File file = LittleFS.open(path, "r");
  if (!file) {
      Serial.println("Failed to open json file. ");
      return false;
  }
  JsonDocument doc;
  const auto err = deserializeJson(doc, file);
  file.close(); 

  if (err) {
    Serial.println(err.c_str());
    return false;
  }

  if (!validateStatusDocument(doc)) {
    return false;
  }

  loadPage(doc, page);
  return true;
}

bool sameToday(const PagesData& previous, const PagesData& incoming) {
  if (previous.todayPage.size() != incoming.todayPage.size()) {
    return false;
  } 

  for (size_t index = 0; index < previous.todayPage.size(); ++index) {
    const TaskItem& oldItem = previous.todayPage[index];
    const TaskItem& newItem = incoming.todayPage[index];

    if (oldItem.task != newItem.task || oldItem.done != newItem.done) {
      return false;
    }
  }
  return true;
}

bool sameProject(const PagesData& previous, const PagesData& incoming) {
  if (previous.projectPage.size() != incoming.projectPage.size()) {
    return false;
  } 

  for (size_t index = 0; index < previous.projectPage.size(); ++index) {
    const ProjectItem& oldItem = previous.projectPage[index];
    const ProjectItem& newItem = incoming.projectPage[index];

    if (oldItem.nextAction != newItem.nextAction || 
        oldItem.notes != newItem.notes || 
        oldItem.progress != newItem.progress || 
        oldItem.subTasks.size() != newItem.subTasks.size() || 
        oldItem.title != newItem.title) {
      return false;
    }
    for (size_t i = 0; i < oldItem.subTasks.size(); ++i) {
      const TaskItem& oldTask = oldItem.subTasks[i];
      const TaskItem& newTask = newItem.subTasks[i];

      if (oldTask.task != newTask.task || oldTask.done != newTask.done) {
        return false;
      }
    }
  }
  return true;
}

bool sameJournal(const PagesData& previous, const PagesData& incoming) {
  if (previous.journalPage.size() != incoming.journalPage.size()) {
    return false;
  } 

  for (size_t index = 0; index < previous.journalPage.size(); ++index) {
    const JournalItem& oldItem = previous.journalPage[index];
    const JournalItem& newItem = incoming.journalPage[index];

    if (oldItem.catalogue != newItem.catalogue || oldItem.text != newItem.text) {
      return false;
    }
  }
  return true;
}