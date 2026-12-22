#include "App.Base/Modules/SceneManagerModule.h"

#include "App.Base/ECS/AppConfigLoader.h"

#include "App.Base/Systems/CircleMovementSystem.h"
#include "App.Base/Systems/MovementSystem.h"
#include "App.Base/Systems/GPUDataUpdateSystem.h"
#include "App.Base/Systems/LookAtTargetSystem.h"
#include "App.Base/Systems/SplineFollowSystem.h"
#include "Common/Logger.h"
#include "Engine.Core/System.h"

#include <exception>
#include <string>
#include <unordered_set>

SceneManagerModule::SceneManagerModule(GameTimer* timer)
    : _timer(timer)
{
}

SceneManagerModule::~SceneManagerModule()
{
    
}

void SceneManagerModule::Initialize()
{
    
}

void SceneManagerModule::Uninitialize()
{
    _systemVector.clear();

    for (auto& world : _worldVector)
    {
        if (world)
        {
            OnWorldDestroyed.Broadcast(*world);
        }
    }

    _worldVector.clear();
}

bool SceneManagerModule::LoadScene(
    const std::filesystem::path& scenePath,
    const AppConfig& appConfig)
{
    Logger::Info("SceneManagerModule::LoadScene path:\n{}", scenePath.u8string());

    Uninitialize();

    SceneConfig sceneConfig;

    try
    {
        sceneConfig = AppConfigLoader::LoadSceneConfig(scenePath);
    }
    catch (const std::exception& exception)
    {
        Logger::Error("Scene yaml load failed: {}", exception.what());
        return false;
    }

    Logger::Info("SceneManagerModule::LoadScene world count: {}", sceneConfig.Worlds.size());

    for (const SceneWorldConfig& sceneWorldConfig : sceneConfig.Worlds)
    {
        Logger::Info("SceneManagerModule::LoadScene loading world yaml:\n{}", sceneWorldConfig.Path.u8string());

        if (!LoadConfiguredWorld(sceneWorldConfig, appConfig))
        {
            return false;
        }
    }

    return true;
}

bool SceneManagerModule::LoadConfiguredWorld(
    const SceneWorldConfig& sceneWorldConfig,
    const AppConfig& appConfig)
{
    Logger::Info("LoadConfiguredWorld sceneWorldConfig.Path:\n{}", sceneWorldConfig.Path.u8string());

    WorldConfig worldConfig;

    try
    {
        worldConfig = AppConfigLoader::LoadWorldConfig(sceneWorldConfig.Path);
    }
    catch (const std::exception& exception)
    {
        Logger::Error("World yaml load failed: {}", exception.what());
        return false;
    }
    

    WorldDesc desc;
    desc.Name = !worldConfig.Name.empty()
        ? worldConfig.Name
        : sceneWorldConfig.Name;
    desc.WorldFilePath = sceneWorldConfig.Path;

    auto world = std::make_unique<World>(desc);
    World* worldPtr = world.get();

    OnWorldCreated.Broadcast(*worldPtr);

    if (!world->Load())
    {
        Logger::Error("World::Load failed: {}", desc.WorldFilePath.u8string());
        OnWorldDestroyed.Broadcast(*worldPtr);
        return false;
    }

    _worldVector.push_back(std::move(world));

    if (!AddSystemsFromConfig(worldPtr, worldConfig, appConfig))
    {
        UnloadWorld(_worldVector.size() - 1);
        return false;
    }

    return true;
}

bool SceneManagerModule::AddSystemsFromConfig(
    World* world,
    const WorldConfig& worldConfig,
    const AppConfig& appConfig)
{
    if (!world)
    {
        return false;
    }

    std::vector<SystemConfig> systems = worldConfig.Systems;

    std::stable_sort(
        systems.begin(),
        systems.end(),
        [](const SystemConfig& a, const SystemConfig& b)
        {
            return a.Priority < b.Priority;
        }
    );

    for (const SystemConfig& systemConfig : systems)
    {
        if (appConfig.IsSystemBanned(systemConfig.Name))
        {
            continue;
        }

        if (!AddSystemByName(world, systemConfig))
        {
            return false;
        }
    }

    return true;
}

bool SceneManagerModule::AddSystemByName(
    World* world,
    const SystemConfig& systemConfig)
{
    if (!world)
    {
        return false;
    }

    if (systemConfig.Name.empty())
    {
        return false;
    }

    const uint8_t priority = ToSystemPriority(systemConfig.Priority);

    if (systemConfig.Name == "MovementSystem")
    {
        AddSystem<MovementSystem>(world, priority);
        return true;
    }

    if (systemConfig.Name == "CircleMovementSystem")
    {
        AddSystem<CircleMovementSystem>(world, priority);
        return true;
    }

    if (systemConfig.Name == "SplineFollowSystem")
    {
        AddSystem<SplineFollowSystem>(world, priority);
        return true;
    }

    if (systemConfig.Name == "LookAtTargetSystem")
    {
        AddSystem<LookAtTargetSystem>(world, priority);
        return true;
    }

    if (systemConfig.Name == "GPUDataUpdateSystem")
    {
        AddSystem<GPUDataUpdateSystem>(world, priority);
        return true;
    }

    Logger::Error("Unknown system name: {}", systemConfig.Name);
    return false;
}

uint8_t SceneManagerModule::ToSystemPriority(int priority)
{
    if (priority < 0)
    {
        return 0;
    }

    if (priority > 255)
    {
        return 255;
    }

    return static_cast<uint8_t>(priority);
}

bool SceneManagerModule::LoadWorld(const std::filesystem::path& path)
{
    WorldDesc desc;
    desc.WorldFilePath = path;

    auto world = std::make_unique<World>(desc);

    World& worldRef = *world;
    OnWorldCreated.Broadcast(worldRef);

    if (!world->Load())
    {
        OnWorldDestroyed.Broadcast(worldRef);
        return false;
    }

    _worldVector.push_back(std::move(world));
    return true;
}

bool SceneManagerModule::UnloadWorld(size_t index)
{
    if (index >= _worldVector.size()) { return false; }
    
    World* worldToRemove = _worldVector[index].get();
    _systemVector.erase(std::remove_if(_systemVector.begin(), _systemVector.end(),
            [worldToRemove](const SystemEntry& entry)
            {
                return entry.world == worldToRemove;
            }
        ),
        _systemVector.end()
    );

    OnWorldDestroyed.Broadcast(*worldToRemove);

    _worldVector.erase(_worldVector.begin() + index);
    return true;
}

bool SceneManagerModule::SaveWorld(World* world, const std::filesystem::path& path)
{
    if (!world)
    {
        return false;
    }

    return world->Save(path);
}

bool SceneManagerModule::SaveScene()
{
    if (_worldVector.empty())
    {
        return false;
    }

    std::unordered_set<std::filesystem::path> paths;
    for (const auto& world : _worldVector)
    {
        if (world->GetPath().empty() || !paths.emplace(world->GetPath()).second)
        {
            Logger::Error("Cannot save scene with an empty or duplicate world path: {}", world->GetPath().u8string());
            return false;
        }
    }

    bool saved = true;
    for (const auto& world : _worldVector)
    {
        saved = SaveWorld(world.get(), world->GetPath()) && saved;
    }
    return saved;
}

World* SceneManagerModule::GetWorld(size_t index)
{
    if (index >= _worldVector.size())
    {
        return nullptr;
    }

    return _worldVector[index].get();
}

bool SceneManagerModule::ReplaceScene(std::vector<std::unique_ptr<World>> worlds,
    const std::vector<WorldConfig>& worldConfigs, const AppConfig& appConfig)
{
    if (worlds.size() != worldConfigs.size())
    {
        Logger::Error("ReplaceScene received mismatched world/config counts");
        return false;
    }
    
    for (const auto& world : worlds)
    {
        if (!world)
        {
            Logger::Error("ReplaceScene received a null world");
            return false;
        }
    }
    
    Uninitialize();
    
    for (size_t i = 0; i < worldConfigs.size(); ++i)
    {
        World* world = worlds[i].get();
        
        _worldVector.push_back(std::move(worlds[i]));
        OnWorldCreated.Broadcast(*world);
        
        if (!AddSystemsFromConfig(world, worldConfigs[i], appConfig))
        {
            Logger::Error("Failed to install systems for staged world {}", i);
            
            Uninitialize();
            return false;
        }
    }
    
    return true;
}

size_t SceneManagerModule::GetWorldCount() const
{
    return _worldVector.size();
}

void SceneManagerModule::OnUpdate()
{
    Tick(_timer->DeltaTime());
}

void SceneManagerModule::OnRender()
{
}

bool SceneManagerModule::ShouldTick()
{
    return true;
}

bool SceneManagerModule::ShouldRender()
{
    return false;
}

void SceneManagerModule::Tick(float dt)
{
    for (auto& entry : _systemVector)
    {
        if (!entry.world || entry.world->IsPaused())
        {
            continue;
        }

        entry.system->Tick(*entry.world, dt);
    }
}
