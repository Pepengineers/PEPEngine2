#include "BistroSubmission.h"
#include "Techniques/UI/BistroComparePanel.h"
#include "Common/RuntimePaths.h"
#include "Engine.Core/Logging/Logger.h"
#include <windows.h>
#include <winhttp.h>
#include <objbase.h>
#include <future>
#include <memory>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ole32.lib")

namespace
{
using Internet = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

DWORD Upload(std::wstring token, std::string page)
{
    GUID guid{};
    wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, text, 40)) return 0;
    std::string id(36, ' ');
    if (WideCharToMultiByte(CP_UTF8, 0, text + 1, 36, id.data(), 36, nullptr, nullptr) != 36) return 0;
    const auto boundary = "Bistro-" + id;
    const auto headers = L"Authorization: Bearer " + token +
        L"\r\nContent-Type: multipart/form-data; boundary=" + std::wstring(boundary.begin(), boundary.end()) + L"\r\n";
    page.insert(0, "--" + boundary + "\r\nContent-Disposition: form-data; name=\"url\"\r\n\r\n"
        "https://bistro.invalid/results/" + id + "\r\n--" + boundary +
        "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"Bistro.html\"\r\n"
        "Content-Type: text/html\r\n\r\n");
    page += "\r\n--" + boundary + "--\r\n";
    if (page.size() > MAXDWORD) return 0;

    Internet session(WinHttpOpen(L"PEPEngine2-Bistro/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        nullptr, nullptr, 0), WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 5000, 5000, 15000, 15000)) return 0;
    Internet connection(WinHttpConnect(session.get(), L"karakeep.pepengineers.ru",
        INTERNET_DEFAULT_HTTPS_PORT, 0), WinHttpCloseHandle);
    if (!connection) return 0;
    Internet request(WinHttpOpenRequest(connection.get(), L"POST", L"/api/v1/bookmarks/singlefile",
        nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    const DWORD size = static_cast<DWORD>(page.size());
    if (!request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
        !WinHttpSendRequest(request.get(), headers.c_str(), DWORD(-1), page.data(), size, size, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) return 0;
    DWORD status = 0, bytes = sizeof(status);
    WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        nullptr, &status, &bytes, nullptr);
    return status;
}
}

void BistroSubmission::OnCompleted(std::string_view runId) noexcept
{
    try
    {
        const auto ini = Engine::Core::GetExecutableDirectory() / "Config" / "Karakeep.ini";
        if (!std::filesystem::is_regular_file(ini)) return;
        auto page = BistroComparePanel{}.ExportCompleted(runId);
        if (page.empty() || !GetPrivateProfileIntW(L"Karakeep", L"Enabled", 0, ini.c_str())) return;
        wchar_t key[256]{};
        const auto length = GetPrivateProfileStringW(L"Karakeep", L"ApiToken", L"", key, 256, ini.c_str());
        if (!length || length >= 255 || std::wstring_view(key).find_first_not_of(
            L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::wstring_view::npos)
        {
            Log::Warning("Bistro", "Missing or invalid Karakeep token. HTML saved locally.");
            return;
        }
        // Block local paths in diagnostics or settings, even if future reports add new fields.
        if (page.find(":\\") != page.npos || page.find(":/Users/") != page.npos ||
            page.find("\\\\") != page.npos || page.find("file:///") != page.npos)
        {
            Log::Warning("Bistro", "Potential local path in HTML. Kept locally.");
            return;
        }
        static const bool consent = MessageBoxW(nullptr,
            L"Automatically send this and subsequent completed Bistro HTML reports during this session "
            L"to karakeep.pepengineers.ru?\n\nReports include run ID and time, hardware, settings, "
            L"frame timings and results. Everyone with the shared study key can access them. "
            L"The server receives your IP address.\n\nNo keeps reports local in BenchmarkResults\\Exports. "
            L"Restart to choose again.", L"Bistro - Share benchmark results?", MB_YESNO | MB_DEFBUTTON2 |
            MB_ICONQUESTION | MB_TASKMODAL) == IDYES;
        if (!consent) return;

        static std::future<void> pending;
        pending = std::async(std::launch::async, [token = std::wstring(key), html = std::move(page)]() mutable {
            const auto status = Upload(std::move(token), std::move(html));
            if (status == 201) Log::Info("Bistro", "Karakeep accepted HTML report.");
            else Log::Warning("Bistro", "Karakeep upload unconfirmed. HTML saved locally. HTTP status ", status);
        });
    }
    catch (...)
    {
        Log::Warning("Bistro", "HTML export or upload unavailable. SQLite result saved locally.");
    }
}
