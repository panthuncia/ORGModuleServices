#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ORGModuleServices/Facade/Backend.h>
#include <ORGModuleServices/Modules/CommandService.h>
#include <ORGModuleServices/Modules/DebugPanelService.h>
#include <ORGModuleServices/Modules/DeviceInfoService.h>
#include <ORGModuleServices/Modules/ModuleHost.h>
#include <ORGModuleServices/Modules/ModulePipelineService.h>
#include <ORGModuleServices/Modules/ReadbackService.h>
#include <ORGModuleServices/Modules/SettingsService.h>
#include <ORGModuleServices/Modules/ShaderInterfaceService.h>
#include <ORGModuleServices/Modules/UpscalerHintsService.h>

// The host's services, as a facade module reaches them. Each getter returns the host's service or null; a module keeps
// working without a service it does not get. The helpers below do the common steps with each, and return an empty result
// when the service is missing.
//
// Registrations (commands, panels, setting subscriptions) are RAII: the returned org::modules::Registration undoes them
// when it goes. Module::Keep holds one for the module's life.
namespace org::modules::facade {

using org::modules::Registration;

// The shader interfaces one pass uses, found in the host (Services::Interfaces). Defines() is what the pass's pipelines add
// so that the interfaces' HLSL compiles: hand it to Services::ComputePipeline. Builder::UseInterface declares an interface's
// resources.
class InterfaceSet {
public:
	// Every required interface was found.
	bool Complete() const noexcept { return m_missing.empty(); }
	// The required interfaces the host does not implement.
	const std::vector<std::string>& Missing() const noexcept { return m_missing; }
	// An interface of the set, or null when the host does not implement it.
	const org::modules::ShaderInterface* Find(std::string_view id) const noexcept {
		for (const auto& [name, found] : m_found) {
			if (name == id) return found;
		}
		return nullptr;
	}
	const std::vector<org::modules::PipelineShaderDefine>& Defines() const noexcept { return m_defines; }

private:
	friend class Services;
	void Add(const org::modules::IShaderInterfaceService* service, std::string_view id, bool required) {
		const org::modules::ShaderInterface* found = service ? service->FindInterface(id) : nullptr;
		if (!found && required) m_missing.emplace_back(id);
		if (found) {
			for (const auto& [name, value] : found->defines) {
				const std::wstring wideName(name.begin(), name.end());
				const bool known = std::any_of(m_defines.begin(), m_defines.end(), [&](const auto& define) { return define.name == wideName; });
				if (!known) m_defines.push_back({wideName, std::wstring(value.begin(), value.end())});
			}
		}
		m_found.emplace_back(std::string(id), found);
	}

	std::vector<std::pair<std::string, const org::modules::ShaderInterface*>> m_found;
	std::vector<org::modules::PipelineShaderDefine> m_defines;
	std::vector<std::string> m_missing;
};

class Services {
public:
	Services() = default;
	explicit Services(org::modules::IModuleHost* host) : m_host(host) {
		if (!m_host) return;
		m_settings = m_host->GetService<org::modules::ISettingsService>();
		m_commands = m_host->GetService<org::modules::ICommandService>();
		m_readback = m_host->GetService<org::modules::IReadbackService>();
		m_panels = m_host->GetService<org::modules::IDebugPanelService>();
		m_device = m_host->GetService<org::modules::IDeviceInfoService>();
		m_pipelines = m_host->GetService<org::modules::IModulePipelineService>();
		m_interfaces = m_host->GetService<org::modules::IShaderInterfaceService>();
		m_upscaler = m_host->GetService<org::modules::IUpscalerHintsService>();
	}

	org::modules::IModuleHost* Host() const noexcept { return m_host; }
	org::modules::ISettingsService* Settings() const noexcept { return m_settings; }
	org::modules::ICommandService* Commands() const noexcept { return m_commands; }
	org::modules::IReadbackService* Readback() const noexcept { return m_readback; }
	org::modules::IDebugPanelService* Panels() const noexcept { return m_panels; }
	org::modules::IDeviceInfoService* Device() const noexcept { return m_device; }
	org::modules::IModulePipelineService* Pipelines() const noexcept { return m_pipelines; }
	org::modules::IShaderInterfaceService* ShaderInterfaces() const noexcept { return m_interfaces; }
	org::modules::IUpscalerHintsService* UpscalerHints() const noexcept { return m_upscaler; }

	// Settings. Reads fall back when the service or the setting is missing.
	bool RegisterSetting(const org::modules::SettingDesc& desc) const { return m_settings && m_settings->RegisterSetting(desc); }
	bool GetBool(std::string_view id, bool fallback = false) const { return m_settings ? m_settings->GetBool(id, fallback) : fallback; }
	int64_t GetInt(std::string_view id, int64_t fallback = 0) const { return m_settings ? m_settings->GetInt(id, fallback) : fallback; }
	double GetFloat(std::string_view id, double fallback = 0.0) const { return m_settings ? m_settings->GetFloat(id, fallback) : fallback; }
	Registration OnSettingChanged(std::string_view id, std::function<void(const org::modules::SettingValue&)> onChange) const {
		return m_settings ? m_settings->SubscribeSetting(id, std::move(onChange)) : Registration{};
	}

	// Commands: JSON text in and out (CommandService.h).
	Registration Command(std::string name, std::string help, org::modules::CommandHandler handler) const {
		if (!m_commands) return {};
		return m_commands->RegisterCommand(org::modules::CommandDesc{std::move(name), std::move(help)}, std::move(handler));
	}

	// A Dear ImGui panel in the host's debug UI.
	Registration Panel(std::string name, std::function<void()> draw) const {
		return m_panels ? m_panels->RegisterPanel(std::move(name), std::move(draw)) : Registration{};
	}

	// A graph resource's end-of-frame contents, by its name in the host's graph. False when refused or without the service.
	bool ReadbackAfterGraph(std::string_view resourceName, org::modules::ReadbackCallback callback, const org::RangeSpec& range = {}) const {
		return m_readback && m_readback->RequestAfterGraph(resourceName, range, std::move(callback));
	}

	// The primary device, or null.
	const org::modules::DeviceInfo* DeviceInfo() const { return m_device ? &m_device->GetDeviceInfo() : nullptr; }

	// Pipelines. The shader root maps a virtual prefix ("HairShaders/") to the module's shader directory, and lists the
	// named-slot prefixes its shaders use ("Hair::", "HairIn::").
	bool ShaderRoot(std::string virtualPrefix, std::filesystem::path directory, std::vector<std::string> slotPrefixes) const {
		if (!m_pipelines) return false;
		org::modules::ShaderRootDesc root;
		root.virtualPrefix = std::move(virtualPrefix);
		root.directory = std::move(directory);
		root.slotPrefixes = std::move(slotPrefixes);
		return m_pipelines->RegisterShaderRoot(root);
	}
	// A compute pipeline on the module ABI. defines first, then the interfaces' defines. Call it from a pass's Declare:
	// declaring the same description again returns the same pipeline. Empty without the service.
	Pipeline ComputePipeline(std::wstring path, std::wstring entry, std::string name, const InterfaceSet* interfaces = nullptr,
		std::vector<org::modules::PipelineShaderDefine> defines = {}) const {
		if (!m_pipelines) return {};
		auto desc = org::modules::ComputePipeline(std::move(path), std::move(entry), std::move(name), std::move(defines));
		if (interfaces) desc.defines.insert(desc.defines.end(), interfaces->Defines().begin(), interfaces->Defines().end());
		return m_pipelines->DeclarePipeline(desc);
	}
	Pipeline GraphicsPipeline(org::modules::GraphicsPipelineDesc desc, const InterfaceSet* interfaces = nullptr) const {
		if (!m_pipelines) return {};
		if (interfaces) desc.defines.insert(desc.defines.end(), interfaces->Defines().begin(), interfaces->Defines().end());
		return m_pipelines->DeclarePipeline(desc);
	}
	CommandSignature Signature(const org::modules::CommandSignatureDesc& desc) const {
		return m_pipelines ? m_pipelines->DeclareCommandSignature(desc) : CommandSignature{};
	}

	// Finds the shader interfaces a pass uses. Complete() is false when a required one is missing.
	InterfaceSet Interfaces(std::initializer_list<std::string_view> required, std::initializer_list<std::string_view> optional = {}) const {
		InterfaceSet set;
		for (const std::string_view id : required) set.Add(m_interfaces, id, true);
		for (const std::string_view id : optional) set.Add(m_interfaces, id, false);
		return set;
	}

private:
	org::modules::IModuleHost* m_host = nullptr;
	org::modules::ISettingsService* m_settings = nullptr;
	org::modules::ICommandService* m_commands = nullptr;
	org::modules::IReadbackService* m_readback = nullptr;
	org::modules::IDebugPanelService* m_panels = nullptr;
	org::modules::IDeviceInfoService* m_device = nullptr;
	org::modules::IModulePipelineService* m_pipelines = nullptr;
	org::modules::IShaderInterfaceService* m_interfaces = nullptr;
	org::modules::IUpscalerHintsService* m_upscaler = nullptr;
};

} // namespace org::modules::facade
