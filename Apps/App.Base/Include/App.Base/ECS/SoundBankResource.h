#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

// Staged loading can supply bank bytes before Wwise acquires the resource.
struct SoundBankResource
{
	std::string Asset;
	std::filesystem::path Path;
	std::vector<char> PreparedData;
};

using SoundBanks = std::unordered_map<std::string, SoundBankResource>;

std::vector<char> ReadSoundBank(const std::filesystem::path& path);
