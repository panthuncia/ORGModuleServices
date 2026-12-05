#include <ORGModuleServices/Modules/DefaultModuleHost.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <map>
#include <mutex>

namespace org::modules {

namespace {

bool InRange(const SettingDesc& desc, double value) {
    if (desc.minimum && value < *desc.minimum) return false;
    if (desc.maximum && value > *desc.maximum) return false;
    return true;
}

// The value as the setting's type, or none when it does not convert or is outside the range.
std::optional<SettingValue> ConvertSetting(const SettingDesc& desc, const SettingValue& value) {
    switch (desc.type) {
    case SettingType::Bool:
        if (const auto* b = std::get_if<bool>(&value)) return SettingValue{ *b };
        if (const auto* i = std::get_if<int64_t>(&value); i && (*i == 0 || *i == 1)) return SettingValue{ *i != 0 };
        return std::nullopt;
    case SettingType::Int:
    case SettingType::Enum: {
        int64_t integer = 0;
        if (const auto* i = std::get_if<int64_t>(&value)) {
            integer = *i;
        } else if (const auto* d = std::get_if<double>(&value)) {
            // An integral double, as BasicRenderer's WriteSettingValue accepts one.
            if (!std::isfinite(*d) || std::trunc(*d) != *d || std::fabs(*d) > 9.0e15) return std::nullopt;
            integer = static_cast<int64_t>(*d);
        } else {
            return std::nullopt;
        }
        if (desc.type == SettingType::Enum && !desc.enumNames.empty()) {
            if (integer < 0 || integer >= static_cast<int64_t>(desc.enumNames.size())) return std::nullopt;
        } else if (!InRange(desc, static_cast<double>(integer))) {
            return std::nullopt;
        }
        return SettingValue{ integer };
    }
    case SettingType::Float: {
        double number = 0.0;
        if (const auto* d = std::get_if<double>(&value)) {
            number = *d;
        } else if (const auto* i = std::get_if<int64_t>(&value)) {
            number = static_cast<double>(*i);
        } else {
            return std::nullopt;
        }
        if (std::isnan(number) || !InRange(desc, number)) return std::nullopt;
        return SettingValue{ number };
    }
    case SettingType::String:
        if (const auto* s = std::get_if<std::string>(&value)) return SettingValue{ *s };
        return std::nullopt;
    }
    return std::nullopt;
}

using SettingCallback = std::function<void(const SettingValue&)>;

} // namespace

// Settings.

struct DefaultSettingsService::State {
    struct Entry {
        SettingDesc desc;
        SettingValue value;
        std::map<uint64_t, std::shared_ptr<const SettingCallback>> subscribers;
    };
    mutable std::mutex mutex;
    std::map<std::string, Entry, std::less<>> entries;
    uint64_t nextToken = 1;
};

DefaultSettingsService::DefaultSettingsService() : m_state(std::make_shared<State>()) {}
DefaultSettingsService::~DefaultSettingsService() = default;

bool DefaultSettingsService::RegisterSetting(const SettingDesc& desc) {
    if (desc.id.empty()) return false;
    const auto initial = ConvertSetting(desc, desc.defaultValue);
    if (!initial) return false;
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->entries.find(desc.id);
    if (found == m_state->entries.end()) {
        m_state->entries.emplace(desc.id, State::Entry{ desc, *initial, {} });
        return true;
    }
    State::Entry& entry = found->second;
    if (entry.desc.type != desc.type) return false;
    // Registered again: keep the value it holds when it still fits the new range. A value it can no longer hold resets to
    // the default without running subscribers (a module made again is configuring, not changing, its setting).
    if (const auto kept = ConvertSetting(desc, entry.value)) {
        entry.value = *kept;
    } else {
        entry.value = *initial;
    }
    entry.desc = desc;
    return true;
}

std::optional<SettingValue> DefaultSettingsService::GetSetting(std::string_view id) const {
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->entries.find(id);
    if (found == m_state->entries.end()) return std::nullopt;
    return found->second.value;
}

bool DefaultSettingsService::SetSetting(std::string_view id, const SettingValue& value) {
    std::vector<std::shared_ptr<const SettingCallback>> callbacks;
    SettingValue written;
    {
        std::scoped_lock lock(m_state->mutex);
        const auto found = m_state->entries.find(id);
        if (found == m_state->entries.end()) return false;
        State::Entry& entry = found->second;
        const auto converted = ConvertSetting(entry.desc, value);
        if (!converted) return false;
        if (*converted == entry.value) return true;
        entry.value = *converted;
        written = *converted;
        callbacks.reserve(entry.subscribers.size());
        for (const auto& [token, callback] : entry.subscribers) callbacks.push_back(callback);
    }
    for (const auto& callback : callbacks) (*callback)(written);
    return true;
}

Registration DefaultSettingsService::SubscribeSetting(std::string_view id, std::function<void(const SettingValue&)> onChange) {
    if (!onChange) return {};
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->entries.find(id);
    if (found == m_state->entries.end()) return {};
    const uint64_t token = m_state->nextToken++;
    found->second.subscribers.emplace(token, std::make_shared<const SettingCallback>(std::move(onChange)));
    return Registration([weak = std::weak_ptr<State>(m_state), key = std::string(id), token] {
        const auto state = weak.lock();
        if (!state) return;
        std::scoped_lock lock(state->mutex);
        if (const auto entry = state->entries.find(key); entry != state->entries.end()) entry->second.subscribers.erase(token);
    });
}

std::vector<SettingDesc> DefaultSettingsService::Settings() const {
    std::scoped_lock lock(m_state->mutex);
    std::vector<SettingDesc> settings;
    settings.reserve(m_state->entries.size());
    for (const auto& [id, entry] : m_state->entries) settings.push_back(entry.desc);
    return settings;
}

// Commands.

struct DefaultCommandService::State {
    struct Entry {
        CommandDesc desc;
        std::shared_ptr<const CommandHandler> handler;
        uint64_t token = 0;
    };
    mutable std::mutex mutex;
    std::map<std::string, Entry, std::less<>> commands;
    uint64_t nextToken = 1;
};

DefaultCommandService::DefaultCommandService() : m_state(std::make_shared<State>()) {}
DefaultCommandService::~DefaultCommandService() = default;

Registration DefaultCommandService::RegisterCommand(CommandDesc desc, CommandHandler handler) {
    if (desc.name.empty() || !handler) return {};
    std::scoped_lock lock(m_state->mutex);
    const uint64_t token = m_state->nextToken++;
    std::string name = desc.name;
    m_state->commands[name] = State::Entry{ std::move(desc), std::make_shared<const CommandHandler>(std::move(handler)), token };
    return Registration([weak = std::weak_ptr<State>(m_state), name = std::move(name), token] {
        const auto state = weak.lock();
        if (!state) return;
        std::scoped_lock lock(state->mutex);
        // Only the command this registration made: a later registration of the name replaced it and owns it now.
        if (const auto found = state->commands.find(name); found != state->commands.end() && found->second.token == token) {
            state->commands.erase(found);
        }
    });
}

CommandReply DefaultCommandService::Dispatch(std::string_view name, std::string_view argsJson) const {
    std::shared_ptr<const CommandHandler> handler;
    std::string command;
    {
        std::scoped_lock lock(m_state->mutex);
        const auto found = m_state->commands.find(name);
        if (found == m_state->commands.end()) return CommandReply::Error("unknown command '" + std::string(name) + "'");
        handler = found->second.handler;
        command = found->first;
    }
    try {
        return (*handler)(CommandRequest{ command, argsJson.empty() ? std::string_view("{}") : argsJson });
    } catch (const std::exception& exception) {
        return CommandReply::Error(exception.what());
    }
}

bool DefaultCommandService::Contains(std::string_view name) const {
    std::scoped_lock lock(m_state->mutex);
    return m_state->commands.find(name) != m_state->commands.end();
}

std::vector<CommandDesc> DefaultCommandService::Commands() const {
    std::scoped_lock lock(m_state->mutex);
    std::vector<CommandDesc> commands;
    commands.reserve(m_state->commands.size());
    for (const auto& [name, entry] : m_state->commands) commands.push_back(entry.desc);
    return commands;
}

// Debug panels.

struct DefaultDebugPanelService::State {
    struct Entry {
        uint64_t token = 0;
        std::string name;
        std::shared_ptr<const std::function<void()>> draw;
    };
    mutable std::mutex mutex;
    std::vector<Entry> panels;  // registration order
    uint64_t nextToken = 1;
};

DefaultDebugPanelService::DefaultDebugPanelService() : m_state(std::make_shared<State>()) {}
DefaultDebugPanelService::~DefaultDebugPanelService() = default;

Registration DefaultDebugPanelService::RegisterPanel(std::string name, std::function<void()> draw) {
    if (!draw) return {};
    std::scoped_lock lock(m_state->mutex);
    const uint64_t token = m_state->nextToken++;
    m_state->panels.push_back(State::Entry{ token, std::move(name), std::make_shared<const std::function<void()>>(std::move(draw)) });
    return Registration([weak = std::weak_ptr<State>(m_state), token] {
        const auto state = weak.lock();
        if (!state) return;
        std::scoped_lock lock(state->mutex);
        std::erase_if(state->panels, [token](const State::Entry& entry) { return entry.token == token; });
    });
}

void DefaultDebugPanelService::DrawPanels(
    const std::function<void(const std::string& name, const std::function<void()>& draw)>& drawPanel) const {
    if (!drawPanel) return;
    std::vector<State::Entry> panels;
    {
        std::scoped_lock lock(m_state->mutex);
        panels = m_state->panels;
    }
    for (const auto& panel : panels) drawPanel(panel.name, *panel.draw);
}

size_t DefaultDebugPanelService::PanelCount() const {
    std::scoped_lock lock(m_state->mutex);
    return m_state->panels.size();
}

// Shader interfaces.

struct DefaultShaderInterfaceService::State {
    mutable std::mutex mutex;
    std::map<std::string, const ShaderInterface*, std::less<>> current;
    // Every implementation ever registered, replaced ones included, so FindInterface's pointers stay valid.
    std::vector<std::unique_ptr<const ShaderInterface>> owned;
};

DefaultShaderInterfaceService::DefaultShaderInterfaceService() : m_state(std::make_unique<State>()) {}
DefaultShaderInterfaceService::~DefaultShaderInterfaceService() = default;

const ShaderInterface* DefaultShaderInterfaceService::FindInterface(std::string_view id) const {
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->current.find(id);
    return found == m_state->current.end() ? nullptr : found->second;
}

void DefaultShaderInterfaceService::RegisterInterface(ShaderInterface shaderInterface) {
    if (shaderInterface.id.empty()) return;
    auto owned = std::make_unique<const ShaderInterface>(std::move(shaderInterface));
    std::scoped_lock lock(m_state->mutex);
    m_state->current[owned->id] = owned.get();
    m_state->owned.push_back(std::move(owned));
}

std::vector<std::string> DefaultShaderInterfaceService::InterfaceIds() const {
    std::scoped_lock lock(m_state->mutex);
    std::vector<std::string> ids;
    ids.reserve(m_state->current.size());
    for (const auto& [id, shaderInterface] : m_state->current) ids.push_back(id);
    return ids;
}

// Telemetry.

struct DefaultTelemetryService::State {
    mutable std::mutex mutex;
    std::map<std::string, int64_t, std::less<>> gauges;
    std::map<std::string, int64_t, std::less<>> counters;
    std::map<std::string, uint64_t, std::less<>> samples;
};

DefaultTelemetryService::DefaultTelemetryService() : m_state(std::make_unique<State>()) {}
DefaultTelemetryService::~DefaultTelemetryService() = default;

void DefaultTelemetryService::SetGauge(std::string_view name, int64_t value) {
    std::scoped_lock lock(m_state->mutex);
    if (const auto found = m_state->gauges.find(name); found != m_state->gauges.end()) {
        found->second = value;
    } else {
        m_state->gauges.emplace(std::string(name), value);
    }
}

void DefaultTelemetryService::AddCounter(std::string_view name, int64_t delta) {
    std::scoped_lock lock(m_state->mutex);
    if (const auto found = m_state->counters.find(name); found != m_state->counters.end()) {
        found->second += delta;
    } else {
        m_state->counters.emplace(std::string(name), delta);
    }
}

void DefaultTelemetryService::MaxGauge(std::string_view name, int64_t value) {
    std::scoped_lock lock(m_state->mutex);
    if (const auto found = m_state->gauges.find(name); found != m_state->gauges.end()) {
        found->second = std::max(found->second, value);
    } else {
        m_state->gauges.emplace(std::string(name), value);
    }
}

void DefaultTelemetryService::Record(std::string_view name, uint64_t) {
    std::scoped_lock lock(m_state->mutex);
    if (const auto found = m_state->samples.find(name); found != m_state->samples.end()) {
        ++found->second;
    } else {
        m_state->samples.emplace(std::string(name), 1u);
    }
}

std::optional<uint64_t> DefaultTelemetryService::Samples(std::string_view name) const {
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->samples.find(name);
    if (found == m_state->samples.end()) return std::nullopt;
    return found->second;
}

std::optional<int64_t> DefaultTelemetryService::Gauge(std::string_view name) const {
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->gauges.find(name);
    if (found == m_state->gauges.end()) return std::nullopt;
    return found->second;
}

std::optional<int64_t> DefaultTelemetryService::Counter(std::string_view name) const {
    std::scoped_lock lock(m_state->mutex);
    const auto found = m_state->counters.find(name);
    if (found == m_state->counters.end()) return std::nullopt;
    return found->second;
}

// The host.

DefaultModuleHost::DefaultModuleHost() = default;

DefaultModuleHost::DefaultModuleHost(rhi::Device device) {
    if (device) m_deviceInfo = std::make_unique<DefaultDeviceInfoService>(QueryDeviceInfo(device));
}

DefaultModuleHost::~DefaultModuleHost() = default;

void* DefaultModuleHost::QueryService(std::string_view id, uint32_t version) {
    for (const auto& provided : m_provided) {
        if (provided.id == id && provided.version == version) return provided.service;
    }
    if (id == ISettingsService::kId && version == ISettingsService::kVersion) return static_cast<ISettingsService*>(&m_settings);
    if (id == ICommandService::kId && version == ICommandService::kVersion) return static_cast<ICommandService*>(&m_commands);
    if (id == IDebugPanelService::kId && version == IDebugPanelService::kVersion) return static_cast<IDebugPanelService*>(&m_panels);
    if (id == IShaderInterfaceService::kId && version == IShaderInterfaceService::kVersion) {
        return static_cast<IShaderInterfaceService*>(&m_shaderInterfaces);
    }
    if (id == ITelemetryService::kId && version == ITelemetryService::kVersion) return static_cast<ITelemetryService*>(&m_telemetry);
    if (id == IDeviceInfoService::kId && version == IDeviceInfoService::kVersion && m_deviceInfo) {
        return static_cast<IDeviceInfoService*>(m_deviceInfo.get());
    }
    return nullptr;
}

void DefaultModuleHost::SetDeviceInfo(DeviceInfo info) {
    m_deviceInfo = std::make_unique<DefaultDeviceInfoService>(std::move(info));
}

void DefaultModuleHost::ProvideService(std::string_view id, uint32_t version, void* service) {
    std::erase_if(m_provided, [&](const Provided& provided) { return provided.id == id && provided.version == version; });
    if (service) m_provided.push_back(Provided{ std::string(id), version, service });
}

} // namespace org::modules
