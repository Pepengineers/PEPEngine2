#pragma once
#include "Engine.Core/ConsoleModule.h"
#include <functional>

#include <Windows.h>
#include <dxgiformat.h>
#include <DirectXCollision.h>
#include <cstddef>
#include <vector>
#include <string>
#include <string_view>
#ifdef _DEBUG
#include <initializer_list>
#include <string_view>
#endif

class GDX12Device;
struct DeviceDesc;
class GDX12CommandList;
class GDX12Texture;
struct GDX12ReconstructionStatus;

namespace Engine::UI
{
    void Initialize(HWND window, GDX12Device* device, int framesInFlight, DXGI_FORMAT format,
        const std::vector<DeviceDesc>& adapters);
    void BeginFrame();
    void DrawReconstructionStatus(const GDX12ReconstructionStatus&, unsigned renderWidth, unsigned renderHeight,
        unsigned outputWidth, unsigned outputHeight);
    void DrawWorldBox(const DirectX::BoundingBox& box, const DirectX::XMFLOAT4X4& viewProjection,
        const char* label, unsigned int color);
    void Render(GDX12CommandList* commands, GDX12Texture* target);
    void ShutdownUI();
    bool HandleMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    bool WantsKeyboardInput();
    bool WantsMouseInput();
    void EnableApplicationUIInput();
    void SetDebugReconstructionStatusVisible(bool visible);
    void SetSettingsEditingEnabled(bool enabled);
    void SetSettingsReset(std::function<std::string()> reset);
    void SetRenderSettingsCheck(std::function<std::string(const ConsoleVariablePatch&)> check);
    std::string SetSceneTexturesVisible(bool visible);
    void SetLocalShadowDistribution(std::function<std::string()> layout);
    void HideSettings();
    bool SettingsVisible();
    bool HasActiveToolInteraction();
    void OpenSettings();
    void EnableDebugUI(); // Startup opt-in for non-Debug builds.
    bool DebugUIVisible();
}
