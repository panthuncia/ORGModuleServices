#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <ORGModuleServices/Modules/ModuleHost.h>

namespace org::modules {

enum class SettingType : uint8_t { Bool, Int, Float, Enum, String };

// A setting's value as a plain value: Bool holds bool, Int and Enum hold int64_t (an enum by its index), Float holds
// double, String holds std::string. BasicRenderer's SettingValue maps onto it (an enum setting by its underlying integer).
using SettingValue = std::variant<bool, int64_t, double, std::string>;

struct SettingDesc {
    std::string id;           // "hair.render.reactiveMask": the module's name first, so ids of two modules never meet
    SettingType type = SettingType::Bool;
    SettingValue defaultValue = false;
    // Int and Float: the inclusive range; none is unbounded. Enum: its range is the names below.
    std::optional<double> minimum;
    std::optional<double> maximum;
    std::vector<std::string> enumNames;  // Enum: the name of each value, 0 first
    std::string category;     // where a settings UI groups it ("Hair/Render")
    std::string description;
};

// Typed settings with defaults, ranges and categories, plus the host's own settings by id.
class ISettingsService {
public:
    static constexpr std::string_view kId = "org.modules.settings";
    static constexpr uint32_t kVersion = 1;

    virtual ~ISettingsService() = default;

    // Registers a module's setting at its default. Registering an id again with the same type keeps the value it holds (a
    // module made again) and takes the new description and range; another type, or a default of the wrong kind, is
    // refused. Returns false when refused.
    virtual bool RegisterSetting(const SettingDesc& desc) = 0;

    // A module's setting or one of the host's, by id (BasicRenderer: any of its settings by name, such as
    // "virtualShadowMapsActive" or "enableScreenSpaceReflections"). None when there is no such setting or it has no plain
    // value.
    virtual std::optional<SettingValue> GetSetting(std::string_view id) const = 0;

    // A reader for one setting, made once and called as often as needed (every frame): it reads what GetSetting(id) would,
    // without looking the id up again where the host can avoid it. Empty when there is no such setting.
    using SettingReader = std::function<std::optional<SettingValue>()>;
    virtual SettingReader MakeSettingReader(std::string_view id) const {
        if (!GetSetting(id)) return {};
        return [this, key = std::string(id)] { return GetSetting(key); };
    }

    // Converts the value to the setting's type and writes it, which runs its subscribers when it changed. An integral
    // double is accepted for an Int, any number for a Float, 0 or 1 for a Bool. Returns false, and writes nothing, when
    // there is no such setting, the value does not convert, or it is outside the range. Writing the value it holds is
    // accepted and runs nothing.
    virtual bool SetSetting(std::string_view id, const SettingValue& value) = 0;

    // Runs onChange with the new value each time the setting changes, on the thread that wrote it, until the registration
    // goes. An empty registration when there is no such setting.
    virtual Registration SubscribeSetting(std::string_view id, std::function<void(const SettingValue&)> onChange) = 0;

    // Typed reads, with a fallback for a missing setting or one of another kind. Numbers convert between Int and Float.
    bool GetBool(std::string_view id, bool fallback = false) const {
        const auto value = GetSetting(id);
        if (!value) return fallback;
        if (const auto* b = std::get_if<bool>(&*value)) return *b;
        if (const auto* i = std::get_if<int64_t>(&*value)) return *i != 0;
        return fallback;
    }
    int64_t GetInt(std::string_view id, int64_t fallback = 0) const {
        const auto value = GetSetting(id);
        if (!value) return fallback;
        if (const auto* i = std::get_if<int64_t>(&*value)) return *i;
        if (const auto* d = std::get_if<double>(&*value)) return static_cast<int64_t>(*d);
        if (const auto* b = std::get_if<bool>(&*value)) return *b ? 1 : 0;
        return fallback;
    }
    double GetFloat(std::string_view id, double fallback = 0.0) const {
        const auto value = GetSetting(id);
        if (!value) return fallback;
        if (const auto* d = std::get_if<double>(&*value)) return *d;
        if (const auto* i = std::get_if<int64_t>(&*value)) return static_cast<double>(*i);
        return fallback;
    }
    std::string GetString(std::string_view id, std::string fallback = {}) const {
        const auto value = GetSetting(id);
        if (!value) return fallback;
        if (const auto* s = std::get_if<std::string>(&*value)) return *s;
        return fallback;
    }
};

} // namespace org::modules
