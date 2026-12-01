#pragma once

#include <cstdint>
#include <Windows.h>

class RenderModule;
class GDX12Texture;
class GDX12CommandList;
class GDX12Device;

namespace Engine::UI
{
    struct EditorUIInitDesc
    {
        HWND WindowHandle = nullptr;
        GDX12Device* Device = nullptr;
        UINT FrameCount = 3;
        //to not drag dependencies, it's converted to long
        long BackBufferFormat = 0;
    };
    
    void Initialize(const EditorUIInitDesc& initDesc);

    void ShutdownUI();

    // handler for forwarding messages to ImGui. returns true if Imgui handled the message
    LRESULT WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void BeginFrame();

    bool BeginDockspace(bool canSave);
    void EndDockspace();
    void DrawSaveStatus(bool saved, float elapsed);

    void Render(GDX12CommandList* cmdList, GDX12Texture* backBuffer);

    bool WantCaptureMouse();
    bool WantCaptureKeyboard();

    std::uint64_t LoadEditorTexture(RenderModule& renderer, const char* path);
}


