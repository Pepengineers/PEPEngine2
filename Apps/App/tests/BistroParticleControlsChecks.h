#pragma once

#include "../src/BistroScene.h"
#include "Engine.Core/ConsoleModule.h"
#include <stdexcept>

inline void CheckBistroParticleControls()
{
    const auto require = [](bool condition, const char* message)
    {
        if (!condition) throw std::runtime_error(message);
    };
    using namespace BistroParticles;
    auto& quality = ConsoleModule{}.FindConsoleVariable(L"Render.Particles.Quality");
    auto& enabled = ConsoleModule{}.FindConsoleVariable(L"Render.Particles.Enabled");
    require(quality.GetInt() == 2 && GetBudget() == 500000 && !VolumeEnabled.GetValue() &&
        Simulation.GetValue() == ParticleSimulation::SemiImplicitEuler,
        "Particle controls must preserve authored defaults");
    require(!quality.SetFromString("5") && !Simulation.SetFromString("2"),
        "Particle controls accepted invalid input");
#if defined(_DEBUG) || defined(DEBUG)
    require(!VolumeHalfExtentX.SetFromString("0") && !VolumeHalfExtentY.SetFromString("nan") &&
        !VolumeHalfExtentZ.SetFromString("1000001"), "Particle volumes accepted invalid extents");
#endif
    World world(WorldDesc{});
    Create(world, nullptr);
    unsigned fountains = 0;
    world.GetECS().ForEach<NameComponent, ParticleEmitterComponent>([&](Entity, const NameComponent& name,
        const ParticleEmitterComponent& emitter)
    {
        const auto& settings = emitter.GetSettings();
        const bool fountain = name.value == "BistroEntranceFountain" || name.value == "BistroBlueFountain";
        require(settings.CollisionBoxEnabled == fountain, "Only the entrance fountains must collide with the door");
        if (!fountain) return;
        ++fountains;
        require(settings.DepthCollision && settings.Substeps >= 4 && settings.CollisionRestitution > 0 &&
            settings.CollisionFriction == 0.2f &&
            settings.CollisionRadius >= (std::max)(settings.SizeStart, settings.SizeEnd) *
                (1 + settings.SizeVariation) * settings.RenderScale * 0.707107f,
            "Fountains must bounce against scene depth without their sprite corners penetrating surfaces");
    });
    require(fountains == 2, "Both entrance fountains must retain their collision settings");
    const auto budget = [&]
    {
        UINT result = 0;
        world.GetECS().ForEach<ParticleEmitterComponent>([&](Entity, const ParticleEmitterComponent& emitter)
        {
            if (emitter.IsEnabled()) result += emitter.GetSettings().MaxParticles;
        });
        return result;
    };
    require(budget() == 500000, "Medium must select 500000 particles");
    world.GetECS().ForEach<NameComponent, TransformComponent, ParticleEmitterComponent>(
        [&](Entity, const NameComponent& name, const TransformComponent& transform, const ParticleEmitterComponent& emitter)
        {
            if (name.value != "BistroSparkRain") return;
            const auto& settings = emitter.GetSettings();
            require(emitter.IsEnabled() && emitter.GetBurstTotal() > 0, "Rain must be restored above the pool");
            require(settings.Geometry == ParticleGeometry::WaterDrop && settings.Blend == ParticleBlend::WeightedAlpha &&
                settings.ColorStart.w >= .3f && settings.ColorStart.w <= .5f && settings.ColorStart.z > settings.ColorStart.x &&
                settings.ColorEnd.w > 0 && settings.AngularVelocity == 0,
                "Rain must use visible semi-transparent blue water drops instead of emissive pink discs");
            require(transform.Location == BistroWater::Center + Vector3(0,1000,0) &&
                settings.LifetimeMin >= 1.4f && settings.LifetimeMax >= settings.LifetimeMin &&
                transform.Rotation.y == BistroWater::YawDegrees &&
                settings.ShapeExtents == Vector3(BistroWater::HalfExtent.x,10,BistroWater::HalfExtent.z) &&
                settings.Simulation == ParticleSimulation::SemiImplicitEuler &&
                settings.ConeAngleDegrees == 0 && settings.Wind == Vector3::Zero,
                "Rain must fall over the pool's exact rotated footprint using MGPU integration");
        });
    require(enabled.SetFromString("false"), "Particle disable rejected");
    Update(world);
    require(GetBudget() == 0 && budget() == 0, "Disabled particles must have zero population");
    world.GetECS().ForEach<ParticleEmitterComponent>([&](Entity, const ParticleEmitterComponent& emitter)
    { require(!emitter.IsEnabled(), "Zero budget retained an enabled emitter"); });

    require(enabled.SetFromString("true") && Simulation.SetFromString("1"), "Particle controls update rejected");
#if defined(_DEBUG) || defined(DEBUG)
    require(VolumeEnabled.SetFromString("true") && VolumeHalfExtentX.SetFromString("20") &&
        VolumeHalfExtentY.SetFromString("30") && VolumeHalfExtentZ.SetFromString("40"), "Particle volume update rejected");
#endif
    Update(world);
    uint64_t resetSum = 0;
    world.GetECS().ForEach<ParticleEmitterComponent>([&](Entity, const ParticleEmitterComponent& emitter)
    {
        const auto& settings = emitter.GetSettings();
#if defined(_DEBUG) || defined(DEBUG)
        const auto extents = emitter.GetSettings().Geometry == ParticleGeometry::Firefly ?
            Vector3(BistroArch::SwarmBounds.Extents) - Vector3(10 * (1 + settings.SizeVariation) * settings.RenderScale * 0.707107f) : Vector3(20,30,40);
        require(settings.Shape == ParticleShape::Box && settings.ShapeExtents == extents &&
            settings.VolumeEnabled && settings.VolumeHalfExtents == extents, "Particle volume did not reach each emitter");
#endif
        require(settings.Simulation == ParticleSimulation::SemiImplicitEuler, "Particle integrator did not reach each emitter");
        resetSum += emitter.GetResetRevision();
    });
    Update(world);
    uint64_t unchangedResetSum = 0;
    world.GetECS().ForEach<ParticleEmitterComponent>([&](Entity, const ParticleEmitterComponent& emitter)
    { unchangedResetSum += emitter.GetResetRevision(); });
    require(resetSum == unchangedResetSum, "Unchanged particle controls reset the live pools");
    require(Simulation.SetFromString("0"), "Particle integration switch rejected");
    Update(world);
    unchangedResetSum = 0;
    world.GetECS().ForEach<ParticleEmitterComponent>([&](Entity, const ParticleEmitterComponent& emitter)
    { unchangedResetSum += emitter.GetResetRevision(); });
    require(resetSum == unchangedResetSum, "Changing the integrator unnecessarily reset particles");
#if defined(_DEBUG) || defined(DEBUG)
    require(VolumeEnabled.SetFromString("false") && VolumeHalfExtentX.SetFromString("100") &&
        VolumeHalfExtentY.SetFromString("100") && VolumeHalfExtentZ.SetFromString("100"), "Authored spawn restoration rejected");
#endif
    Update(world);
    world.GetECS().ForEach<EffectComponent, ParticleEmitterComponent>([&](Entity, const EffectComponent& effect,
        const ParticleEmitterComponent& emitter)
    {
        require(emitter.GetSettings().Shape == effect.AuthoredShape && emitter.GetSettings().ShapeExtents == effect.AuthoredExtents &&
            emitter.GetSettings().VolumeEnabled == effect.LayoutVolume, "Disabling the volume must preserve authored confinement");
    });
    require(Simulation.SetFromString("1"), "Particle defaults restore failed");
    Update(world);
    require(budget() == 500000, "Particle budget restoration failed");

    require(!EdgeSamples.SetFromString("0") && !EdgeSamples.SetFromString("5") &&
        !MinPixelSize.SetFromString("nan"), "Invalid particle presentation budgets accepted");
    constexpr float minPixels[] = {1.5f, 0.75f, 0.375f, 0.0f};
    for (const UINT tier : {1u, 2u, 3u, 4u, 1u})
    {
        require(quality.SetFromString(std::to_string(tier)) && EdgeSamples.SetValue(tier) &&
            MinPixelSize.SetValue(minPixels[tier - 1]), "Valid particle tier rejected");
        Update(world);
        require(budget() == GetBudget(tier), "Particle tier must set the combined emitter budget exactly");
        world.GetECS().ForEach<ParticleEmitterComponent>([&](Entity, const ParticleEmitterComponent& emitter)
        {
            const auto& settings = emitter.GetSettings();
            require(emitter.IsEnabled() && settings.MaxParticles > 0 && settings.EdgeSamples == tier &&
                settings.MinPixelSize == minPixels[tier - 1] && settings.Substeps == (settings.DepthCollision ? 4u : 1u),
                "Every particle effect must stay enabled and keep its collision step budget");
        });
    }
    require(quality.SetFromString("2") && EdgeSamples.SetValue(1) && MinPixelSize.SetValue(0), "Particle tier restore failed");
    Update(world);
    require(budget() == 500000, "Medium population did not restore after tier changes");
}
