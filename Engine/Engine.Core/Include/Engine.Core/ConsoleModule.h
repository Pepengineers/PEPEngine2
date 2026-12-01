#pragma once

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Common/Module.h"

enum class EConsoleVariableFlags : std::uint8_t
{
    Default = 0,
    ReadOnly = 1 << 0,
    IniOnly = 1 << 1 // Hidden from the settings editor.
};

constexpr EConsoleVariableFlags operator|(EConsoleVariableFlags Left, EConsoleVariableFlags Right)
{
    return static_cast<EConsoleVariableFlags>(static_cast<unsigned>(Left) | static_cast<unsigned>(Right));
}

enum class EConsoleVariableType : std::uint8_t
{
    Boolean,
    Integer,
    UnsignedInteger,
    FloatingPoint,
    Enumeration
};

struct ConsoleConfigResult
{
    int ErrorLine = 0;
    std::string Error;
};

using ConsoleVariablePatch = std::vector<std::pair<std::wstring, std::string>>;

class ConsoleConfigError final : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class IConsoleVariable
{
public:
    IConsoleVariable(std::wstring_view Name, std::wstring_view Description = {},
        EConsoleVariableFlags Flags = EConsoleVariableFlags::Default);

    virtual ~IConsoleVariable();

    IConsoleVariable(const IConsoleVariable&) = delete;
    IConsoleVariable& operator=(const IConsoleVariable&) = delete;
    IConsoleVariable(IConsoleVariable&&) = delete;
    IConsoleVariable& operator=(IConsoleVariable&&) = delete;

    static uint64_t ValueRevision();
    std::wstring_view GetName() const;

    std::wstring_view GetDescription() const;
    EConsoleVariableFlags GetFlags() const { return Flags; }
    bool HasFlag(EConsoleVariableFlags Flag) const
    {
        return (static_cast<unsigned>(Flags) & static_cast<unsigned>(Flag)) != 0;
    }
    virtual EConsoleVariableType GetType() const = 0;
    virtual int GetEnumCount() const = 0;
    virtual int GetEnumFirstValue() const = 0;
    virtual std::string_view GetEnumValueName(int Value) const = 0;
    virtual bool SetFromString(std::string_view Value) = 0;
    virtual bool IsValidString(std::string_view Value) const = 0;
    virtual std::string GetString() const = 0;
    // Settings edits may save ReadOnly values for the next startup.
    virtual bool SetConfigFromString(std::string_view Value) = 0;
    virtual std::string GetConfigString() const = 0;

    virtual bool GetBool() const = 0;
    virtual int GetInt() const = 0;
    virtual float GetFloat() const = 0;
    virtual uint32_t GetUInt() const = 0;

protected:
    static void NoteValueChange();
    bool CanSetValue() const;
    bool SaveConfigValue(std::string_view Value) const;

private:
    friend class ConsoleModule;
    virtual bool SetTransientFromString(std::string_view Value) = 0;
    std::wstring Name;
    std::wstring Description;
    EConsoleVariableFlags Flags;
};

class ConsoleModule final : public Module
{
public:
    using IniKeyMigration = void (*)(std::wstring&);
    void Initialize() override;
    void InitializeWithOverlay(const std::filesystem::path& Overlay, const std::filesystem::path& Overrides = {},
                                const std::function<void()>& BeforeLock = {}, IniKeyMigration migrate = nullptr,
                                const std::function<void()>& AfterBase = {});

    static std::filesystem::path GetDefaultConfigPath();
    static std::filesystem::path GetOverrideConfigPath();
    ConsoleConfigResult LoadIni(const std::filesystem::path& Path, IniKeyMigration migrate = nullptr);
    static ConsoleConfigResult ReadPatchIni(const std::filesystem::path& Path, ConsoleVariablePatch& Out, IniKeyMigration migrate = nullptr);
    // Call between frames, with jobs quiescent. ReadOnly settings can only be patched during startup.
    ConsoleConfigResult ApplyPatch(const ConsoleVariablePatch& Patch, ConsoleVariablePatch* Previous = nullptr) const;
    ConsoleConfigResult UpdateIni(const std::filesystem::path&, const ConsoleVariablePatch&) const;
    ConsoleConfigResult RemoveIniPrefix(const std::filesystem::path&, std::wstring_view Prefix) const;
    ConsoleConfigResult SavePatchIni(const std::filesystem::path& Path, const ConsoleVariablePatch& Patch) const;

    void Uninitialize() override
    {
    };

    bool RegisterConsoleVariable(IConsoleVariable* variable);
    bool UnregisterConsoleVariable(const IConsoleVariable* variable);
    bool TryFindConsoleVariable(std::wstring_view Name, IConsoleVariable*& OutVariable) const;
    IConsoleVariable& FindConsoleVariable(std::wstring_view Name) const;
    // Sorted snapshot and optional revision are captured together; owners must outlive iteration. Prefix ignores case.
    std::vector<IConsoleVariable*> GetConsoleVariables(std::wstring_view Prefix = {}, uint64_t* Revision = nullptr) const;
    uint64_t GetConsoleVariableRevision() const;

private:
    ConsoleConfigResult EditIni(const std::filesystem::path&, const ConsoleVariablePatch&, std::wstring_view removePrefix) const;
};
