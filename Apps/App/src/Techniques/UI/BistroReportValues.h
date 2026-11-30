#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace BistroReport
{
enum class Change { None, Higher, Lower, Enabled, Disabled, Moved, Switched };
enum class FieldKind { Setting, Technique, Placement, Metric };
struct ComparedField
{
    std::string Key, Label, Before, After;
    Change Delta;
};
ComparedField CompareField(const std::string& key, const std::string& before, const std::string& after,
    FieldKind kind, bool bothRecorded);
const char* ChangeLabel(Change change);
bool IsPlacementDevice(std::string_view key);
using Settings = std::map<std::string, std::string>;
std::optional<double> Number(const std::string& text);
const std::string& Value(const Settings& values, const std::string& key);
std::string DisplayValue(const std::string& key, const std::string& raw);
std::string SettingLabel(std::string_view key);
std::string ImageSummary(const Settings& settings);
std::string QueueAssignments(unsigned mask, const Settings& bits);
using SettingGroups = std::map<std::string, std::vector<const std::string*>>;
SettingGroups GroupSettings(const Settings& before, const Settings& after, bool compared, bool all);
ComparedField SettingRow(const std::string& key, const Settings& before, const Settings& after);
std::vector<ComparedField> TechniqueRows(const Settings& beforeOwners, const Settings& afterOwners,
    const Settings& beforeLevels, const Settings& afterLevels, bool all);
}
