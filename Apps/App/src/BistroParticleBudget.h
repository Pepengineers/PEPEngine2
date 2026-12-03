#pragma once

#include "Common/ConsoleVariables.h"
#include <cmath>

namespace BistroParticles
{
inline constexpr int AuthoredCount = 250000;
inline constexpr int MaxCount = 4194304;
inline AutoConsoleVariable<int> Count(L"Render.Particles.Count", -1,
    L"Total live Bistro particles: -1 uses CountScale, 0 disables, maximum 4194304",
    EConsoleVariableFlags::Default, [](int value) { return value >= -1 && value <= MaxCount; });
inline AutoConsoleVariable<double> CountScale(L"Render.Particles.CountScale", 2.0,
    L"Multiply authored Bistro particle counts; <=0 uses 1, maximum 4194304/250000",
    EConsoleVariableFlags::Default, [](double value) { return value <= double(MaxCount) / AuthoredCount; });

inline unsigned GetBudget(int count, double scale)
{
    return count >= 0 ? unsigned(count) : unsigned(std::round(AuthoredCount * (scale > 0 ? scale : 1)));
}

inline unsigned GetBudget()
{
    return GetBudget(Count.GetValue(), CountScale.GetValue());
}
}
