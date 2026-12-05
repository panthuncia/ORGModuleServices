#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <ORGModuleServices/Modules/ModuleHost.h>

namespace org::modules {

// A module's Dear ImGui panel in the host's debug UI. The host opens a container titled with the panel's name (a window
// or a collapsing section) and calls draw inside it, every frame the container shows, between ImGui's NewFrame and
// Render on the host's UI thread. draw only issues widgets; it links the host's ImGui.
class IDebugPanelService {
public:
    static constexpr std::string_view kId = "org.modules.debug-panel";
    static constexpr uint32_t kVersion = 1;

    virtual ~IDebugPanelService() = default;

    // The panel shows until the registration goes. A second panel of the same name shows beside the first.
    virtual Registration RegisterPanel(std::string name, std::function<void()> draw) = 0;
};

} // namespace org::modules
