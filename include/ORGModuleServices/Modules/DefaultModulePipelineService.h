#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rhi.h>

#include <ORGModuleServices/Modules/ModulePipelineService.h>

namespace org::services {
class ShaderCompiler;
}

// IModulePipelineService for a plain-ORG host (DefaultModuleHost::Provide), built on ORGModuleServices' own pieces: the
// shader compiler (ShaderCompiler.h), the named-slot scan (ShaderSlots/ShaderSlots.h), the virtual include prefixes
// (Programs/ShaderIncludePrefixes.h) and the ABI v1 layouts (ModuleRootLayout.h).
//
// A declaration is built at once, on the calling thread: every stage is preprocessed, the stages' slot names are joined
// (mandatory first, then optional, each sorted, as BasicRenderer's PSOManager orders them), each stage is rewritten and
// compiled, and the pipeline is made on the ABI layout. So "the host waits for every pipeline before the first frame"
// holds trivially, and a failed build is an empty handle, logged. There is no hot reload.
//
// Shader paths: one under a registered prefix (RegisterShaderRoot, or a prefix the host registered itself) is read from the
// prefix's folder; any other is relative to the service's shader root. Includes resolve the same way: the shader root is
// the include directory every build gets.
namespace org::modules {

struct DefaultModulePipelineServiceDesc {
    rhi::Device device;
    // Builds every stage. Must outlive the service.
    org::services::ShaderCompiler* compiler = nullptr;
    // Where a path under no registered prefix is read from, and the include directory of every build.
    std::filesystem::path shaderRoot;
    // Defines every stage gets ahead of its pipeline's own.
    std::vector<PipelineShaderDefine> defines;
    // Name prefixes the slot scan refuses to leave in a rewritten stage (ScanOptions::leftoverPrefixes).
    std::vector<std::string> leftoverPrefixes;
    bool warningsAsErrors = true;
    bool debugInfo = false;
    // Where build failures and refusals go. Empty: stderr.
    std::function<void(std::string_view)> log;
};

class DefaultModulePipelineService final : public IModulePipelineService {
public:
    explicit DefaultModulePipelineService(DefaultModulePipelineServiceDesc desc);
    ~DefaultModulePipelineService() override;
    DefaultModulePipelineService(const DefaultModulePipelineService&) = delete;
    DefaultModulePipelineService& operator=(const DefaultModulePipelineService&) = delete;

    // The prefix becomes a virtual include prefix. The same directory again is accepted; another directory for a
    // registered prefix is refused.
    bool RegisterShaderRoot(const ShaderRootDesc& root) override;
    // A description is identified by its stages, defines and name: declaring it again returns the same pipeline, and a
    // graphics description keeps the states of its first declaration. A failed build is remembered and not tried again.
    ModulePipeline DeclarePipeline(const ComputePipelineDesc& desc) override;
    ModulePipeline DeclarePipeline(const GraphicsPipelineDesc& desc) override;
    ModuleCommandSignature DeclareCommandSignature(const CommandSignatureDesc& desc) override;

    // Declarations whose build failed so far, for a host that checks before its first frame.
    size_t FailedPipelineCount() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

} // namespace org::modules
