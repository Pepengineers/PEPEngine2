#include <App.Base/App.h>
#include <chrono>
#include "Engine.RendererDX12/GDX12Material.h"
#include "App.Base/Modules/AudioModule.h"
#include "Common/Logger.h"

class EditorApp : public App
{
public:
    EditorApp(HINSTANCE hInstance, const std::string& args);
    EditorApp(const EditorApp& rhs) = delete;
    EditorApp& operator =(const EditorApp& rhs) = delete;
    ~EditorApp() override;

    bool Initialize() override;

protected:
    bool StartScene() override;
    bool TickSceneLoad() override;
    void OnKeyUp(WPARAM key) override;
    void OnResize() override;
    void Update(const GameTimer& gameTimer) override;
    void Render(const GameTimer& gameTimer) override;

    void OnMouseDown(WPARAM btnState, int x, int y) override;
    void OnMouseUp(WPARAM btnState, int x, int y) override;
    void OnMouseMove(WPARAM btnState, int x, int y) override;
    void OnMouseWheelMove(WPARAM rotation) override;
    void OnKeyboardInput(const GameTimer& gameTimer) override;
    
    std::string GetAppConfigPath() const override
    {
        return _bAudioTest ? "Configs/App.Editor/AudioTest.yaml" : "Configs/App.Editor/App.yaml";
    }

private:
    void BindAudioTestTextures();
    void SetRustleEnabled(bool bEnabled);

    bool _bAudioTest = false;
    bool _bSynchronousLoad = false;
    bool _bTexturesBound = false;
    uint32_t _globalPlayingId = 0;
    std::chrono::steady_clock::time_point _commitAfter = {};

    POINT _lastMousePos = {};
    float _cameraSpeed = 10.0f;
    float _minCameraSpeed = 0.1f;
    float _maxCameraSpeed = 10000.0f;
};

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE prevInstance, PSTR cmdLine, int showCmd)
{
    // Enable run-time memory check for debug builds.
#if defined(DEBUG) | defined(_DEBUG)
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
#endif

    UNREFERENCED_PARAMETER(prevInstance);
    UNREFERENCED_PARAMETER(showCmd);

    try
    {
        EditorApp TheApp(hInstance, cmdLine);
        if (!TheApp.Initialize())
        {
            return std::string(cmdLine) == "--audio-test-sync" ? EXIT_FAILURE : 0;
        }

        return TheApp.Run();
    }
    catch (DxException& e)
    {
        MessageBox(nullptr, e.ToString().c_str(), L"App Init Failed", MB_OK);
        return 0;
    }
}

EditorApp::EditorApp(HINSTANCE hInstance, const std::string& args)
    : App(hInstance), _bAudioTest(args == "--audio-test" || args == "--audio-test-sync"),
      _bSynchronousLoad(args == "--audio-test-sync")
{
}

EditorApp::~EditorApp()
{
}

bool EditorApp::Initialize()
{
    if (!App::Initialize())
    {
        return false;
    }

    return true;
}

bool EditorApp::StartScene()
{
    if (_bAudioTest)
    {
        SetRustleEnabled(true);
        if (_bSynchronousLoad)
        {
            return LoadStartScene();
        }
        // Let the first phrase play alone on the loading screen even with a tiny mesh.
        _commitAfter = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }
    return App::StartScene();
}

bool EditorApp::TickSceneLoad()
{
    if (_commitAfter != std::chrono::steady_clock::time_point{})
    {
        if (std::chrono::steady_clock::now() < _commitAfter)
        {
            return false;
        }
        _commitAfter = {};
    }
    return App::TickSceneLoad();
}

void EditorApp::SetRustleEnabled(bool bEnabled)
{
    if (bEnabled == (_globalPlayingId != 0))
    {
        return;
    }

    auto audio = GetLocator().GetModule<AudioModule>();
    if (bEnabled)
    {
        _globalPlayingId = audio->PlayGlobal("AudioTest", "Play_Global");
        Logger::Info("AudioTest global playing ID: {}", _globalPlayingId);
    }
    else
    {
        audio->StopGlobal(_globalPlayingId);
        _globalPlayingId = 0;
        Logger::Info("AudioTest rustle stopped");
    }
}

void EditorApp::OnKeyUp(WPARAM key)
{
    if (!_bAudioTest || ((key < '0' || key > '5') && key != 'P' && key != 'M' && key != 'R'))
    {
        return;
    }
    if (key == '5')
    {
        SetRustleEnabled(_globalPlayingId == 0);
        return;
    }

    auto* world = GetLocator().GetModule<SceneManagerModule>()->GetWorld();
    if (!world)
    {
        return;
    }
    if (key == 'P')
    {
        world->SetPaused(!world->IsPaused());
        Logger::Info("AudioTest paused: {}", world->IsPaused());
        return;
    }

    auto audio = GetLocator().GetModule<AudioModule>();
    if (key >= '0' && key <= '4')
    {
        SetRustleEnabled(false);
    }
    world->GetECS().ForEach<NameComponent>([&](Entity entity, NameComponent& name)
    {
        if (key == 'M')
        {
            audio->Pause(*world, entity);
        }
        else if (key == 'R')
        {
            audio->Resume(*world, entity);
        }
        else if (key == '4' || (key == '1' && name.value == "Campfire") ||
            (key == '2' && name.value == "Stream") || (key == '3' && name.value == "Surf"))
        {
            audio->Play(*world, entity);
        }
        else
        {
            audio->Stop(*world, entity);
        }
    });
}

void EditorApp::OnResize()
{
    App::OnResize();
}

void EditorApp::Update(const GameTimer& gameTimer)
{
    if (_bAudioTest && !_bTexturesBound)
    {
        BindAudioTestTextures();
        _bTexturesBound = true;
    }
    App::Update(gameTimer);
}

void EditorApp::Render(const GameTimer& gameTimer)
{
    App::Render(gameTimer);
}

void EditorApp::OnMouseDown(WPARAM btnState, int x, int y)
{
    UNREFERENCED_PARAMETER(btnState);

    _lastMousePos.x = x;
    _lastMousePos.y = y;

    SetCapture(GetWindow()->GetWindowHandle());
}

void EditorApp::OnMouseUp(WPARAM btnState, int x, int y)
{
    UNREFERENCED_PARAMETER(btnState);
    UNREFERENCED_PARAMETER(x);
    UNREFERENCED_PARAMETER(y);

    ReleaseCapture();
}

void EditorApp::OnMouseMove(WPARAM btnState, int x, int y)
{
    if ((btnState & MK_RBUTTON) != 0)
    {
        constexpr float mouseSensitivity = 0.15f;

        const float dx = static_cast<float>(x - _lastMousePos.x) * mouseSensitivity;
        const float dy = static_cast<float>(y - _lastMousePos.y) * mouseSensitivity;

        auto world = GetLocator().GetModule<SceneManagerModule>()->GetWorld();
        auto& camera = world->GetECS().Get<TransformComponent>(world->ActiveCamera);

        camera.Rotation.x += dy;
        camera.Rotation.y -= dx;

        if (camera.Rotation.x > 89.0f)
        {
            camera.Rotation.x = 89.0f;
        }
        if (camera.Rotation.x < -89.0f)
        {
            camera.Rotation.x = -89.0f;
        }

        if (camera.Rotation.y > 180.0f)
        {
            camera.Rotation.y -= 360.0f;
        }
        if (camera.Rotation.y < -180.0f)
        {
            camera.Rotation.y += 360.0f;
        }

        camera.DirtyFlag = true;
    }

    _lastMousePos.x = x;
    _lastMousePos.y = y;
}

void EditorApp::OnMouseWheelMove(WPARAM rotation)
{
    short wheelDelta = GET_WHEEL_DELTA_WPARAM(rotation);

    float speed = _cameraSpeed;
    if (wheelDelta > 0) speed = std::min(speed + 4.0f, _maxCameraSpeed);
    else if (wheelDelta < 0) speed = (std::max)(speed - 4.0f, _minCameraSpeed);

    _cameraSpeed = speed;
}

void EditorApp::OnKeyboardInput(const GameTimer& gameTimer)
{
    const float dt = gameTimer.DeltaTime();
    const float speed = _cameraSpeed;

    auto world = GetLocator().GetModule<SceneManagerModule>()->GetWorld();
    auto& camera = world->GetECS().Get<TransformComponent>(world->ActiveCamera);

    Matrix rotMatrix = Matrix::CreateFromYawPitchRoll(XMConvertToRadians(camera.Rotation.y), 
        XMConvertToRadians(camera.Rotation.x), XMConvertToRadians(camera.Rotation.z));

    //local space
    Vector3 forward = rotMatrix.Forward();
    Vector3 right = rotMatrix.Right();

    //world space
    Vector3 up = Vector3::Up;

    bool moved = false;

    if (GetAsyncKeyState('W') & 0x8000) { camera.Location -= forward * speed * dt; moved = true; }
    if (GetAsyncKeyState('S') & 0x8000) { camera.Location += forward * speed * dt; moved = true; }
    if (GetAsyncKeyState('A') & 0x8000) { camera.Location += right * speed * dt; moved = true; }
    if (GetAsyncKeyState('D') & 0x8000) { camera.Location -= right * speed * dt; moved = true; }
    if (GetAsyncKeyState('Q') & 0x8000) { camera.Location -= up * speed * dt * 0.5f; moved = true; }
    if (GetAsyncKeyState('E') & 0x8000) { camera.Location += up * speed * dt * 0.5f; moved = true; }

    if (moved)
    {
        camera.DirtyFlag = true;
    }
}

void EditorApp::BindAudioTestTextures()
{
    auto renderer = GetLocator().GetModule<RenderModule>();
    auto* world = GetLocator().GetModule<SceneManagerModule>()->GetWorld();
    world->GetECS().ForEach<StaticMeshRenderComponent>([&](Entity, StaticMeshRenderComponent& mesh)
    {
        // Optional images replace the fallback only when available.
        for (auto* material : mesh.Materials)
        {
            if (auto* texture = renderer->FindTextureByName(material->Name))
            {
                if (material->Diffuse != texture)
                {
                    material->Diffuse = texture;
                    material->DirtyFlag = true;
                }
            }
        }
    });
}
