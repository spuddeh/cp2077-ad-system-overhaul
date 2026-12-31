// The settings a player can change in game, on a Mod Settings page. Mod Settings is optional: with it installed these come from its
// user.ini and its menu, and the plugin's ini is not read for them; without it the ini holds every setting.
#pragma once

#include <Windows.h>
#include <RED4ext/RED4ext.hpp>
#include <RED4ext/RTTISystem.hpp>
#include <RED4ext/RTTITypes.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace menu
{
// Mod Settings' C++ interface (its include/ModSettings/ModSettings.hpp). The layout must match.
struct Dependency
{
    RED4ext::CName className;
    RED4ext::CName propertyName;
    RED4ext::CString value;
    void* variable = nullptr;
};

union Value
{
    bool b;
    uint32_t u32;
    int32_t i32;
    float f32;
    uint64_t raw;
};

using Callback = std::function<void(RED4ext::CName aCategory, RED4ext::CName aProperty, Value aValue)>;

struct Variable // interface version 1 and later
{
    const char* modName;
    const char* className;
    const char* categoryName;
    const char* propertyName;
    RED4ext::CName type;
    const char* displayName;
    const char* description;
    uint32_t order;
    Value defaultValue;
    Value stepValue;
    Value minValue;
    Value maxValue;
    std::shared_ptr<Callback> callback;
    Dependency dependency;
};

enum class Kind
{
    Switch,
    Number,
    Choice,
};

struct Setting
{
    const char* name; // the ini's key, and the entry in Mod Settings' user.ini
    const char* category;
    Kind kind;
    int32_t byDefault;
    int32_t least;
    int32_t most;
    int32_t step;
    const char* type; // a choice's enum in the game's type system
    std::vector<const char*> choices;
};

// Mod Settings lists categories in the order of their names' hashes: the number at the end puts each in its place.
constexpr const char* kAds = "AdSystemOverhaul-Ads-1";
constexpr const char* kPerformance = "AdSystemOverhaul-Performance-1";
constexpr const char* kSigns = "AdSystemOverhaul-Signs-10";
constexpr const char* kReports = "AdSystemOverhaul-Reports-10";

constexpr const char* kSection = "AdSystemOverhaul";

inline const std::vector<Setting>& Settings()
{
    static const std::vector<Setting> all = {
        {"AnimatedAds", kAds, Kind::Switch, 1},
        {"AdVariety", kAds, Kind::Switch, 1},
        {"UnusedAds", kAds, Kind::Switch, 1},
        {"SameAdOnReturn", kAds, Kind::Switch, 1},
        {"DistrictGroups", kAds, Kind::Switch, 1},
        {"OwnAdPerBoard", kAds, Kind::Switch, 1},
        {"OverrideSetAds", kAds, Kind::Choice, 0, 0, 2, 1, "AdSystemOverhaulSetAds", {"Keep", "Ordinary", "All"}},
        {"TestPattern", kAds, Kind::Switch, 0},
        {"LiveAdCap", kPerformance, Kind::Number, 512, 32, 1024, 16},
        {"PoolSize", kPerformance, Kind::Choice, 0, 0, 3, 1, "AdSystemOverhaulPoolSize", {"Auto", "Small", "Medium", "Large"}},
        {"AnimateAbove", kPerformance, Kind::Number, 0, 0, 50, 1},
        {"LiveSignCap", kSigns, Kind::Number, 120, 40, 250, 10},
        {"SignMinSize", kSigns, Kind::Choice, 4, 0, 7, 1, "AdSystemOverhaulSignSize",
         {"Game", "32", "64", "128", "256", "512", "1024", "2048"}},
        {"Diagnostics", kReports, Kind::Switch, 0},
    };
    return all;
}

inline std::atomic<int32_t> g_values[32];
inline std::atomic<bool> g_changed{false};
inline bool g_installed = false;
inline bool g_tooOld = false; // Mod Settings is there, but its release cannot show the page

inline int Find(const char* aName)
{
    const auto& all = Settings();
    for (size_t i = 0; i < all.size(); ++i)
    {
        if (std::strcmp(all[i].name, aName) == 0)
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// The setting's value when the menu holds it.
inline bool Get(const char* aName, int32_t& aValue)
{
    const int i = g_installed ? Find(aName) : -1;
    if (i < 0)
    {
        return false;
    }
    aValue = g_values[i].load();
    return true;
}

inline int32_t Parse(const Setting& aSetting, const std::string& aText)
{
    if (aText.empty())
    {
        return aSetting.byDefault;
    }
    if (aSetting.kind == Kind::Switch)
    {
        return aText == "true" || aText == "1" ? 1 : 0;
    }
    for (size_t i = 0; i < aSetting.choices.size(); ++i)
    {
        if (aText == aSetting.choices[i])
        {
            return static_cast<int32_t>(i);
        }
    }
    char* end = nullptr;
    const long number = std::strtol(aText.c_str(), &end, 10);
    return end == aText.c_str() ? aSetting.byDefault
                                : (std::clamp)(static_cast<int32_t>(number), aSetting.least, aSetting.most);
}

// Reads the saved values straight from Mod Settings' file: some settings are used before Mod Settings hands any out.
inline bool ReadSaved()
{
    wchar_t exe[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
    {
        return false;
    }
    std::wstring root(exe);
    for (int i = 0; i < 3; ++i) // <game>/bin/x64/Cyberpunk2077.exe
    {
        root = root.substr(0, root.find_last_of(L"\\/"));
    }
    root += L"\\red4ext\\plugins\\mod_settings\\";
    std::ifstream file(root + L"mod_settings.dll", std::ios::binary);
    if (!file)
    {
        return false;
    }
    // Releases without the ApiVersion export lay Variable out differently and know no lists.
    const std::string code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (code.find("ApiVersion") == std::string::npos)
    {
        g_tooOld = true;
        return false;
    }
    const std::wstring saved = root + L"user.ini";
    const auto& all = Settings();
    for (size_t i = 0; i < all.size(); ++i)
    {
        const std::string name(all[i].name);
        wchar_t text[64] = {};
        GetPrivateProfileStringW(L"AdSystemOverhaul", std::wstring(name.begin(), name.end()).c_str(), L"", text, 64, saved.c_str());
        std::string plain;
        for (const wchar_t* c = text; *c; ++c)
        {
            plain += static_cast<char>(*c);
        }
        g_values[i] = Parse(all[i], plain);
    }
    g_installed = true;
    return true;
}

inline void OnValue(RED4ext::CName, RED4ext::CName aProperty, Value aValue)
{
    const auto& all = Settings();
    for (size_t i = 0; i < all.size(); ++i)
    {
        if (aProperty != RED4ext::CName(all[i].name))
        {
            continue;
        }
        const int32_t value = all[i].kind == Kind::Switch ? (aValue.b ? 1 : 0) : (std::clamp)(aValue.i32, all[i].least, all[i].most);
        if (g_values[i].exchange(value) != value)
        {
            g_changed = true;
        }
        return;
    }
}

// Adds the page. Runs once every plugin has loaded and the game's types exist, before the scripts load.
inline void AddPage()
{
    const HMODULE module = GetModuleHandleW(L"mod_settings.dll");
    const auto add = module ? reinterpret_cast<void (*)(Variable*)>(GetProcAddress(module, "AddVariable")) : nullptr;
    const auto version = module ? reinterpret_cast<uint32_t (*)()>(GetProcAddress(module, "ApiVersion")) : nullptr;
    if (!g_installed || !add || !version || version() < 1)
    {
        return;
    }
    static std::vector<std::string> texts;
    static std::vector<Variable> page;
    static const auto callback = std::make_shared<Callback>(&OnValue);
    const auto& all = Settings();
    texts.reserve(all.size() * 2); // the page keeps pointers into both
    page.reserve(all.size());
    auto* rtti = RED4ext::CRTTISystem::Get();
    for (size_t i = 0; i < all.size(); ++i)
    {
        const Setting& s = all[i];
        const char* title = texts.emplace_back(std::string(kSection) + "-" + s.name).c_str();
        const char* about = texts.emplace_back(std::string(kSection) + "-" + s.name + "-About").c_str();
        Variable& v = page.emplace_back();
        v.modName = "Ad System Overhaul";
        v.className = kSection;
        v.categoryName = s.category;
        v.propertyName = s.name;
        v.displayName = title;
        v.description = about;
        v.order = static_cast<uint32_t>(i);
        v.defaultValue.raw = v.stepValue.raw = v.minValue.raw = v.maxValue.raw = 0;
        v.callback = callback;
        if (s.kind == Kind::Switch)
        {
            v.type = "Bool";
            v.defaultValue.b = s.byDefault != 0;
        }
        else
        {
            v.type = "Int32";
            v.defaultValue.i32 = s.byDefault;
            v.stepValue.i32 = s.step;
            v.minValue.i32 = s.least;
            v.maxValue.i32 = s.most;
            if (s.kind == Kind::Choice)
            {
                auto* type = new RED4ext::CEnum(RED4ext::CNamePool::Add(s.type), 4);
                for (size_t c = 0; c < s.choices.size(); ++c)
                {
                    type->hashList.EmplaceBack(RED4ext::CNamePool::Add(s.choices[c]));
                    type->valueList.EmplaceBack(static_cast<int64_t>(c));
                }
                rtti->RegisterType(type);
                v.type = s.type;
            }
        }
        add(&v);
    }
}
} // namespace menu
