#pragma once

#include "Engine.Core/System.h"
#include "Engine.Core/BenchmarkEngine.h"
#include "App.Base/ECS/World.h"
#include "App.Base/Modules/RenderModule.h"
#include "App.Base/Systems/LookAtTargetSystem.h"

class BillboardSystem final : public System
{
public:
    void Tick(World& world, float) override
    {
        auto renderer = BenchmarkEngine::GetLocator().GetModule<RenderModule>();
        auto* cameraWorld = renderer->GetCameraWorld();
        const Entity camera = renderer->GetCameraEntity();
        if (!cameraWorld || !cameraWorld->GetECS().Has<TransformComponent>(camera))
        {
            return;
        }

        const auto position = cameraWorld->GetECS().Get<TransformComponent>(camera).Location;
        world.GetECS().ForEach<BillboardComponent, TransformComponent>(
            [&](Entity, BillboardComponent&, TransformComponent& transform)
            {
                // BillboardQuad faces local -Z, so point its +Z away from the camera.
                const Vector3 offset = transform.Location - position;
                if (offset.LengthSquared() < 0.0001f) { return; }

                const Vector3 rotation = MakeEulerFromForwardLH(offset);
                if (transform.Rotation != rotation)
                {
                    transform.Rotation = rotation;
                    transform.DirtyFlag = true;
                }
            });
    }
};
