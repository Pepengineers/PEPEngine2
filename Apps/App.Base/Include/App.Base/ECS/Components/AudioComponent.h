#pragma once

#include <string>

#include "Engine.Core/ECS/Component.h"

// Shared playback settings for one world source.
struct AudioComponent : ComponentTag
{
	std::string Bank;
	std::string Event;
	bool bAutoPlay = false;
	bool bLoop = false;
	float Volume = 1.0f;
};
