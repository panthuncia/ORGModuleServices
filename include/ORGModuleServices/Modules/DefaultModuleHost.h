#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rhi.h>

#include <ORGModuleServices/Modules/CommandService.h>
#include <ORGModuleServices/Modules/DebugPanelService.h>
#include <ORGModuleServices/Modules/DefaultPublicationService.h>
#include <ORGModuleServices/Modules/DeviceInfoService.h>
#include <ORGModuleServices/Modules/ModuleHost.h>
#include <ORGModuleServices/Modules/SettingsService.h>
#include <ORGModuleServices/Modules/ShaderInterfaceService.h>
#include <ORGModuleServices/Modules/TelemetryService.h>

// An in-memory module host for plain-ORG hosts and tests: settings, commands, debug panels, shader interfaces, telemetry
// (recorded), device info and, once enabled, publication (EnablePublication). It has no
// readback, pipeline or upscaler service of its own; a host that has them hands them in with Provide. Every service is
// safe to call from any thread; callbacks (subscribers, handlers, panels) run outside its locks, so they may call it.
namespace org::modules {

class DefaultSettingsService final : public ISettingsService {
public:
    DefaultSettingsService();
    ~DefaultSettingsService() override;
    DefaultSettingsService(const DefaultSettingsService&) = delete;
    DefaultSettingsService& operator=(const DefaultSettingsService&) = delete;

    bool RegisterSetting(const SettingDesc& desc) override;
    std::optional<SettingValue> GetSetting(std::string_view id) const override;
    bool SetSetting(std::string_view id, const SettingValue& value) override;
    Registration SubscribeSetting(std::string_view id, std::function<void(const SettingValue&)> onChange) override;

    // Every registered setting's description, sorted by id (for a settings UI).
    std::vector<SettingDesc> Settings() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

class DefaultCommandService final : public ICommandService {
public:
    DefaultCommandService();
    ~DefaultCommandService() override;
    DefaultCommandService(const DefaultCommandService&) = delete;
    DefaultCommandService& operator=(const DefaultCommandService&) = delete;

    Registration RegisterCommand(CommandDesc desc, CommandHandler handler) override;

    // Runs a command. argsJson is handed to the handler as the request text, unchanged (empty becomes "{}"); this host
    // parses no JSON, so it adds no "command" member. An unknown command, or a handler that throws, is an error reply.
    CommandReply Dispatch(std::string_view name, std::string_view argsJson) const;
    bool Contains(std::string_view name) const;
    // Every command, sorted by name.
    std::vector<CommandDesc> Commands() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

class DefaultDebugPanelService final : public IDebugPanelService {
public:
    DefaultDebugPanelService();
    ~DefaultDebugPanelService() override;
    DefaultDebugPanelService(const DefaultDebugPanelService&) = delete;
    DefaultDebugPanelService& operator=(const DefaultDebugPanelService&) = delete;

    Registration RegisterPanel(std::string name, std::function<void()> draw) override;

    // Hands every panel to drawPanel in registration order: the host opens a container titled name and calls draw in it.
    void DrawPanels(const std::function<void(const std::string& name, const std::function<void()>& draw)>& drawPanel) const;
    size_t PanelCount() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

class DefaultDeviceInfoService final : public IDeviceInfoService {
public:
    explicit DefaultDeviceInfoService(DeviceInfo info) : m_info(std::move(info)) {}
    const DeviceInfo& GetDeviceInfo() const override { return m_info; }

private:
    DeviceInfo m_info;
};

// Shader interfaces by id. Replacing one keeps the replaced implementation alive, so a pointer FindInterface returned stays
// valid for as long as the service.
class DefaultShaderInterfaceService final : public IShaderInterfaceService {
public:
    DefaultShaderInterfaceService();
    ~DefaultShaderInterfaceService() override;
    DefaultShaderInterfaceService(const DefaultShaderInterfaceService&) = delete;
    DefaultShaderInterfaceService& operator=(const DefaultShaderInterfaceService&) = delete;

    const ShaderInterface* FindInterface(std::string_view id) const override;
    void RegisterInterface(ShaderInterface shaderInterface) override;

    // Every registered interface's id, sorted.
    std::vector<std::string> InterfaceIds() const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

// Telemetry kept in memory: each gauge's latest value and each counter's sum, by name.
class DefaultTelemetryService final : public ITelemetryService {
public:
    DefaultTelemetryService();
    ~DefaultTelemetryService() override;
    DefaultTelemetryService(const DefaultTelemetryService&) = delete;
    DefaultTelemetryService& operator=(const DefaultTelemetryService&) = delete;

    void SetGauge(std::string_view name, int64_t value) override;
    void AddCounter(std::string_view name, int64_t delta) override;
    void MaxGauge(std::string_view name, int64_t value) override;
    void Record(std::string_view name, uint64_t value) override;  // counts samples (Samples)
    bool Enabled() const override { return true; }

    // None when the gauge or counter was never written.
    std::optional<int64_t> Gauge(std::string_view name) const;
    std::optional<int64_t> Counter(std::string_view name) const;
    std::optional<uint64_t> Samples(std::string_view name) const;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

class DefaultModuleHost final : public IModuleHost {
public:
    // Without device info: IDeviceInfoService is missing until SetDeviceInfo.
    DefaultModuleHost();
    // Device info from the device (QueryDeviceInfo).
    explicit DefaultModuleHost(rhi::Device device);
    ~DefaultModuleHost() override;
    DefaultModuleHost(const DefaultModuleHost&) = delete;
    DefaultModuleHost& operator=(const DefaultModuleHost&) = delete;

    void* QueryService(std::string_view id) override;

    // A service implemented elsewhere (readback, pipelines), which then answers its id ahead of a built-in
    // one. Null removes it. The service must outlive its use through this host. Not for use while modules query.
    template<ModuleService T>
    void Provide(T* service) {
        ProvideService(T::kId, static_cast<void*>(service));
    }

    // Set before modules query: it replaces the service a module may hold.
    void SetDeviceInfo(DeviceInfo info);
    // The publication service over ORGModuleServices' state graph (DefaultPublicationService.h), which then answers
    // IModulePublicationService. It needs the host's upload service, so it is made on request. Set before modules query: it
    // replaces the service a module may hold. The host calls its AcceptPublished at each frame boundary. Defined in
    // ORGModuleServices::ModulePublication (it runs on the async state graph): a host that calls it links that target.
    DefaultModulePublicationService& EnablePublication(DefaultModulePublicationService::Config config);
    // Null until EnablePublication.
    DefaultModulePublicationService* Publication() { return m_publication.get(); }

    DefaultSettingsService& Settings() { return m_settings; }
    DefaultCommandService& Commands() { return m_commands; }
    DefaultDebugPanelService& Panels() { return m_panels; }
    DefaultShaderInterfaceService& ShaderInterfaces() { return m_shaderInterfaces; }
    DefaultTelemetryService& Telemetry() { return m_telemetry; }

    CommandReply Dispatch(std::string_view name, std::string_view argsJson) const { return m_commands.Dispatch(name, argsJson); }

private:
    struct Provided {
        std::string id;
        void* service = nullptr;
    };
    void ProvideService(std::string_view id, void* service);

    DefaultSettingsService m_settings;
    DefaultCommandService m_commands;
    DefaultDebugPanelService m_panels;
    DefaultShaderInterfaceService m_shaderInterfaces;
    DefaultTelemetryService m_telemetry;
    std::unique_ptr<DefaultDeviceInfoService> m_deviceInfo;
    // Shared, so its deleter is EnablePublication's: the base library does not link the publication target.
    std::shared_ptr<DefaultModulePublicationService> m_publication;
    std::vector<Provided> m_provided;
};

} // namespace org::modules
