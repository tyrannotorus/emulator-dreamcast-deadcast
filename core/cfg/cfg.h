// From Flycast, changed for Deadcast by tyrannotorus since 2026-10-31: https://github.com/tyrannotorus/emulator-dreamcast-deadcast
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

namespace config
{

bool open();
int loadInt(const std::string& section, const std::string& key, int def = 0);
void saveInt(const std::string& section, const std::string& key, int value);
int64_t loadInt64(const std::string& section, const std::string& key, int64_t def = 0);
void saveInt64(const std::string& section, const std::string& key, int64_t value);
std::string loadStr(const std::string& section, const std::string& key, const std::string& def = {});
void saveStr(const std::string& section, const std::string& key, const std::string& value);
bool loadBool(const std::string& section, const std::string& key, bool def = false);
void saveBool(const std::string& section, const std::string& key, bool value);
float loadFloat(const std::string& section, const std::string& key, float def = 0.f);
void saveFloat(const std::string& section, const std::string& key, float value);
void setTransient(const std::string& section, const std::string& key, const std::string& value);
bool isTransient(const std::string& section, const std::string& key);
// Deadcast: a transient value dropped (the saved one again)
void clearTransient(const std::string& section, const std::string& key);

void parseCommandLine(int argc, const char * const argv[]);

void setAutoSave(bool autoSave);
bool hasSection(const std::string& section);
void deleteSection(const std::string& section);
void deleteEntry(const std::string& section, const std::string& key);
// Deadcast: key deleted from every section (an option's "section.name": each game's own value of it)
void deleteEntry(const std::string& key);
// Deadcast: whether emu.cfg has [section] key
bool hasEntry(const std::string& section, const std::string& key);

std::vector<std::string> getEntries(const std::string& section);
}
