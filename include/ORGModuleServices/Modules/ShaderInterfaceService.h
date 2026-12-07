#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Shader interfaces: HLSL a module calls but the host implements. A module that needs something only the host can do on
// the GPU (evaluate its lights, write its G-buffer, rasterize into its shadow map, load its camera) names an interface by
// id ("hair.lighting"), documents the HLSL functions it expects, and includes the interface's file. The host registers
// an implementation: the file the module's include resolves to, and the host resources that code reads or writes. The
// module's pass declares those resources (they are the host's names, not the module's) and adds the defines to its
// pipelines. Ids carry no version: the module and the host's HLSL are compiled together from source, so a mismatch fails to
// compile. A module that must keep old hosts working through an incompatible change gives the new form a new id.
namespace org::modules {

enum class ShaderInterfaceAccess : uint8_t {
	ShaderResource,
	UnorderedAccess,
	ConstantBuffer,
};

// One resource the host's implementation names in HLSL (ResourceDescriptorIndex(<name>)).
struct ShaderInterfaceResource {
	std::string name;
	ShaderInterfaceAccess access = ShaderInterfaceAccess::ShaderResource;
	// Declared only when the host has the resource (the implementation reads it with OptionalResourceDescriptorIndex).
	bool optional = false;
	// A texture's mip range when not the whole resource (first mip, count).
	std::optional<std::pair<uint32_t, uint32_t>> mips;
	// The view when not the resource's default: an ORG SRVViewType (ShaderResource) or UAVViewType (UnorderedAccess) value,
	// e.g. a full Texture2DArray view of a texture array.
	std::optional<uint32_t> viewType;
};

struct ShaderInterface {
	std::string id;
	// What the module writes after #include: a path under a registered shader include prefix, e.g.
	// "HairHost/hairLighting.hlsli" (IModulePipelineService::RegisterShaderRoot or the host's own prefix table).
	std::string include;
	std::vector<ShaderInterfaceResource> resources;
	// Added to every pipeline of the module that includes the interface.
	std::vector<std::pair<std::string, std::string>> defines;
};

class IShaderInterfaceService {
public:
	static constexpr std::string_view kId = "org.modules.shader-interfaces";
	static constexpr uint32_t kVersion = 1;

	virtual ~IShaderInterfaceService() = default;

	// The host's implementation of an interface, or nullptr when it has none (the module then leaves out what needs it, or
	// uses a fallback it ships). The pointer stays valid for as long as the service.
	virtual const ShaderInterface* FindInterface(std::string_view id) const = 0;
	// Registers (or replaces) an implementation. Hosts call it at setup, before modules build their graphs.
	virtual void RegisterInterface(ShaderInterface shaderInterface) = 0;
};

} // namespace org::modules
