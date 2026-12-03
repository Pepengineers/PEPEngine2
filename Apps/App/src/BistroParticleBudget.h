#pragma once

#include "Engine.RendererDX12/GDX12Particles.h"
#include <array>

namespace BistroParticles
{
inline constexpr unsigned GetBudget(int quality)
{
    constexpr std::array<unsigned, 5> population{0, 250000, 500000, 1000000, 2000000};
    return population.at(quality);
}

inline unsigned GetBudget()
{
    const auto settings = GetParticleSettings();
    return GetBudget(settings.Enabled ? settings.Quality : 0);
}
}
