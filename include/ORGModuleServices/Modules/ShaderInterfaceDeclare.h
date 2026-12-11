#pragma once

#include <string_view>
#include <vector>

#include "Render/PassBuilders.h"
#include "Render/RenderGraph/RenderGraph.h"

#include <ORGModuleServices/Modules/ShaderInterfaceService.h>

// Declaring a shader interface's resources on a pass. A module's pass that includes an interface's HLSL declares the resources
// the host listed for it (IShaderInterfaceService::FindInterface), with the access, mips and view the host gave each: those are
// the host's names, which its HLSL reads by name, so the pass takes no view of them.
namespace org::modules {

// How one interface's resources are declared on a pass.
struct ShaderInterfaceDeclareOptions {
	// Declare the optional resources, each only when the graph has it. False leaves them out (a pass that reads them only
	// while a host feature is on).
	bool includeOptional = true;
	// Treat every resource as optional: declare each only when the graph has it.
	bool allOptional = false;
	// Declare the unordered-access resources. False declares only the reads, for a pass whose use of the interface never
	// writes what it lists.
	bool includeUnorderedAccess = true;
};

// Declares one resource with its access, mips and view.
inline void DeclareShaderInterfaceResource(org::RenderPassBuilder& builder, const ShaderInterfaceResource& resource) {
	const std::string_view name{ resource.name };
	switch (resource.access) {
	case ShaderInterfaceAccess::ShaderResource:
		if (resource.mips) builder.ShaderResource(org::Subresources(org::ResourceIdentifier{ name }, org::Mip{ resource.mips->first, resource.mips->second }));
		else if (resource.viewType) builder.ShaderResource(name, org::SrvView{ *resource.viewType });
		else builder.ShaderResource(name);
		break;
	case ShaderInterfaceAccess::UnorderedAccess:
		if (resource.mips) builder.UnorderedAccess(org::Subresources(org::ResourceIdentifier{ name }, org::Mip{ resource.mips->first, resource.mips->second }));
		else if (resource.viewType) builder.UnorderedAccess(name, org::UavView{ *resource.viewType });
		else builder.UnorderedAccess(name);
		break;
	case ShaderInterfaceAccess::ConstantBuffer:
		builder.ConstantBuffer(name);
		break;
	}
}

// Declares, on one pass, the resources of the interfaces it uses. A resource two of them list the same way (name, access,
// mips and view) is declared once, by the first. An optional resource is declared only when the graph has it: the given
// graph, or else the one the builder declares into.
class ShaderInterfaceDeclarer {
public:
	explicit ShaderInterfaceDeclarer(org::RenderPassBuilder& builder, org::RenderGraph* graph = nullptr)
		: m_builder(builder), m_graph(graph) {}

	// Declares the interface's resources; false (and nothing declared) for a null interface, one the host does not implement.
	bool Declare(const ShaderInterface* shaderInterface, const ShaderInterfaceDeclareOptions& options = {}) {
		if (!shaderInterface) return false;
		for (const ShaderInterfaceResource& resource : shaderInterface->resources) {
			if (resource.access == ShaderInterfaceAccess::UnorderedAccess && !options.includeUnorderedAccess) continue;
			const bool optional = resource.optional || options.allOptional;
			if (resource.optional && !options.includeOptional) continue;
			if (optional && !Has(org::ResourceIdentifier{ std::string_view{ resource.name } })) continue;
			if (Declared(resource)) continue;
			m_declared.push_back(&resource);
			DeclareShaderInterfaceResource(m_builder, resource);
		}
		return true;
	}

private:
	bool Has(const org::ResourceIdentifier& identifier) const {
		return m_graph ? static_cast<bool>(m_graph->RequestResourcePtr(identifier, true)) : m_builder.HasResource(identifier);
	}

	bool Declared(const ShaderInterfaceResource& resource) const {
		for (const ShaderInterfaceResource* declared : m_declared) {
			if (declared->name == resource.name && declared->access == resource.access && declared->mips == resource.mips
				&& declared->viewType == resource.viewType) return true;
		}
		return false;
	}

	org::RenderPassBuilder& m_builder;
	org::RenderGraph* m_graph = nullptr;
	// Into the interfaces declared so far, which the host's service keeps alive.
	std::vector<const ShaderInterfaceResource*> m_declared;
};

} // namespace org::modules
