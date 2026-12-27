#pragma once

#include "App.Base/ECS/Components/AudioComponent.h"

// Both spatial and centered sources use the same distance limits.
struct Audio3DComponent : AudioComponent
{
	bool bSpatialized = true;
	bool bFollowRotation = true;
	float AttenuationStartDistance = 0.0f;
	float MaxDistance = 30.0f;
	int PitchCents = 0;
};
