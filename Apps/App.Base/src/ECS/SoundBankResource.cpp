#include "App.Base/ECS/SoundBankResource.h"

#include <cstdint>
#include <fstream>

#include <stdexcept>

#include "App.Base/ECS/AssetCatalog.h"
#include "App.Base/ECS/YamlReadUtils.h"
#include "Common/Logger.h"

SoundBanks AppYaml::ReadSoundBanks(ryml::NodeRef resources, const std::filesystem::path& owner, const AssetCatalog* catalog)
{
	SoundBanks banks = {};
	if (!resources.is_map())
	{
		throw std::runtime_error(owner.u8string() + " requires a Resources map");
	}
	if (!resources.has_child("SoundBanks"))
	{
		return banks;
	}
	auto entries = resources["SoundBanks"];
	if (!entries.is_seq())
	{
		throw std::runtime_error(owner.u8string() + " requires a SoundBanks sequence");
	}

	const auto& assets = catalog ? *catalog : AssetCatalog::Project();
	for (auto node : entries.children())
	{
		const auto id = AppYaml::ReadString(node, "Id");
		const auto uuid = AppYaml::ReadString(node, "Asset");
		if (id.empty() || uuid.empty() || banks.count(id))
		{
			throw std::runtime_error(owner.u8string()
				+ " invalid or duplicate SoundBank '" + id + "' (requires Id and Asset)");
		}

		SoundBankResource resource = {};
		resource.Asset = uuid;
		resource.Path = assets.DeclaredPath(uuid, owner);
		if (resource.Path.empty() || !std::filesystem::is_regular_file(resource.Path))
		{
			Logger::Error("{}: missing SoundBank '{}' UUID {} at '{}' (check .meta)",
				owner.u8string(), id, uuid, resource.Path.u8string());
		}
		banks.emplace(id, std::move(resource));
	}
	return banks;
}

std::vector<char> ReadSoundBank(const std::filesystem::path& path)
{
	std::ifstream file(path, std::ios::binary | std::ios::ate);
	const std::streamoff length = file.tellg();
	if (length <= 0 || length > UINT32_MAX)
	{
		Logger::Error("Wwise cannot open bank or invalid size: '{}'", path.u8string());
		return {};
	}

	std::vector<char> bytes(static_cast<size_t>(length));
	if (!file.seekg(0).read(bytes.data(), length))
	{
		Logger::Error("Wwise cannot read bank '{}'", path.u8string());
		return {};
	}
	return bytes;
}
