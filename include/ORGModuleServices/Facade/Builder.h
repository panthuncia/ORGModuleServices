#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Render/PassBuilders.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/ResourceIdentifier.h"

#include <ORGModuleServices/Facade/Backend.h>
#include <ORGModuleServices/Facade/Resources.h>
#include <ORGModuleServices/Modules/ShaderInterfaceService.h>

// A pass's declaration, as a facade pass's Declare(Builder&) writes it. Each call declares one access and returns its
// token; the pass keeps the tokens it records with in the struct Declare returns. Declare runs when the graph builds, and
// again whenever the pass says its declaration changed (DeclarationChanged).
namespace org::modules::facade {

// How UseInterface declares a shader interface's resources.
struct InterfaceUse {
	bool allOptional = false;     // declare every resource only when the graph has it
	bool includeOptional = true;  // false: leave out the resources the interface marks optional
};

namespace detail {
// An unordered-access clear the facade records before the pass's Record (Builder::ClearOnEntry). It is what the C ABI's
// ORG_RG_ACCESS_UNORDERED_ACCESS_CLEAR does, so a module written against either backend gets the same clear.
struct EntryClear {
	org::DeclaredViewToken shaderVisible;
	org::DeclaredViewToken cpuVisible;
	bool integer = true;
	std::array<uint32_t, 4> uintValue{};
	std::array<float, 4> floatValue{};
};
} // namespace detail

class Builder {
public:
	Builder(org::PassBuilder& native, org::RenderGraph* graph) : m_native(native), m_graph(graph) {}
	Builder(const Builder&) = delete;
	Builder& operator=(const Builder&) = delete;

	// Shader-resource read.
	View Read(const ResourceRef& ref) {
		return ViewOf(ref, [&](const auto& target) {
			return m_native.ShaderResource(target, org::SrvView{ref.Variant(), ref.ViewMip(), ref.ViewSlice()});
		});
	}
	// Unordered-access read and write.
	View Write(const ResourceRef& ref) {
		return ViewOf(ref, [&](const auto& target) {
			return m_native.UnorderedAccess(target, org::UavView{ref.Variant(), ref.ViewMip(), ref.ViewSlice()});
		});
	}
	// Constant buffer read.
	View ConstantBuffer(const ResourceRef& ref) {
		return ViewOf(ref, [&](const auto& target) { return m_native.ConstantBuffer(target); });
	}
	// Unordered access that the pass clears itself, mid-pass or conditionally (Recorder::Clear).
	ClearView Clearable(const ResourceRef& ref) {
		ClearView result;
		Declare(ref, [&](const auto& target) {
			const auto use = m_native.UnorderedAccessClear(target, org::UavView{ref.Variant(), ref.ViewMip(), ref.ViewSlice()});
			result.shaderVisible = View(use.View(0));
			result.cpuVisible = View(use.View(1));
			return use;
		});
		return result;
	}
	// Unordered access cleared to value before the pass's Record runs, every time it records. Integer for buffers and integer
	// formats. Returns the shader-visible view.
	View ClearOnEntry(const ResourceRef& ref, std::array<uint32_t, 4> value) {
		const auto clear = Clearable(ref);
		if (clear) m_clears.push_back({clear.shaderVisible.Native(), clear.cpuVisible.Native(), true, value, {}});
		return clear.shaderVisible;
	}
	View ClearOnEntry(const ResourceRef& ref, uint32_t value) { return ClearOnEntry(ref, std::array<uint32_t, 4>{value, value, value, value}); }
	View ClearOnEntry(const ResourceRef& ref, std::array<float, 4> value) {
		const auto clear = Clearable(ref);
		if (clear) m_clears.push_back({clear.shaderVisible.Native(), clear.cpuVisible.Native(), false, {}, value});
		return clear.shaderVisible;
	}
	View ClearOnEntry(const ResourceRef& ref, float value) { return ClearOnEntry(ref, std::array<float, 4>{value, value, value, value}); }

	ResourceToken CopySource(const ResourceRef& ref) {
		return TokenOf(ref, [&](const auto& target) { return m_native.CopySource(target); });
	}
	ResourceToken CopyDestination(const ResourceRef& ref) {
		return TokenOf(ref, [&](const auto& target) { return m_native.CopyDestination(target); });
	}
	ResourceToken IndirectArguments(const ResourceRef& ref) {
		return TokenOf(ref, [&](const auto& target) { return m_native.IndirectArguments(target); });
	}
	// Attachments, for Recorder::BeginRendering and Recorder::DrawFullscreen.
	View RenderTarget(const ResourceRef& ref) {
		return ViewOf(ref, [&](const auto& target) {
			return m_native.RenderTarget(target, org::RtvView{ref.Variant(), ref.ViewMip(), ref.ViewSlice()});
		});
	}
	View DepthWrite(const ResourceRef& ref) {
		return ViewOf(ref, [&](const auto& target) {
			return m_native.DepthReadWrite(target, org::DsvView{ref.Variant(), ref.ViewMip(), ref.ViewSlice()});
		});
	}
	View DepthRead(const ResourceRef& ref) {
		return ViewOf(ref, [&](const auto& target) {
			return m_native.DepthRead(target, org::DsvView{ref.Variant(), ref.ViewMip(), ref.ViewSlice()});
		});
	}

	// Whether the graph has the resource now: always for one the module owns; for a name, whether its binding resolves to a
	// resource. Optional ResourceRefs ask this themselves.
	bool Has(const ResourceRef& ref) const {
		if (ref.IsOwned()) return true;
		if (ref.Name().empty() || !m_graph) return false;
		return static_cast<bool>(m_graph->RequestResourcePtr(org::ResourceIdentifier{ref.Name()}, true));
	}

	// Declares the resources a host's shader interface lists (Services::Interfaces finds them), with the access, mips and view
	// each names. The module's HLSL reads them by name through the interface's include. A resource two interfaces of the pass
	// list is declared once, by the first. False for a null interface.
	bool UseInterface(const org::modules::ShaderInterface* shaderInterface, InterfaceUse use = {}) {
		if (!shaderInterface) return false;
		for (const auto& resource : shaderInterface->resources) {
			if (resource.optional && !use.includeOptional) continue;
			ResourceRef ref(resource.name);
			if (resource.mips) ref.Mips(resource.mips->first, resource.mips->second).ViewAt(0);
			if (resource.viewType) ref.ViewType(*resource.viewType);
			if ((resource.optional || use.allOptional) && !Has(ref)) continue;
			if (std::find(m_interfaceNames.begin(), m_interfaceNames.end(), resource.name) != m_interfaceNames.end()) continue;
			m_interfaceNames.push_back(resource.name);
			switch (resource.access) {
			case org::modules::ShaderInterfaceAccess::ShaderResource: Read(ref); break;
			case org::modules::ShaderInterfaceAccess::UnorderedAccess: Write(ref); break;
			case org::modules::ShaderInterfaceAccess::ConstantBuffer: ConstantBuffer(ref); break;
			}
		}
		return true;
	}

	// The pass is a geometry pass for the graph's statistics.
	Builder& Geometry() { m_native.IsGeometryPass(); return *this; }

	// Backend A.
	org::PassBuilder& Native() noexcept { return m_native; }
	org::RenderGraph* NativeGraph() const noexcept { return m_graph; }

	// The pass adapter's: the clears ClearOnEntry asked for.
	std::vector<detail::EntryClear> TakeEntryClears() { return std::move(m_clears); }

private:
	// Calls declare with the ORG form of ref: a name or a resource, with its range. A resource the module owns gets its
	// module name for the use, so a shader's ResourceDescriptorIndex(<name>) finds it as it finds a declared name. Returns
	// false, declaring nothing, for an optional ref the graph does not have.
	template<class Fn>
	bool Declare(const ResourceRef& ref, Fn&& declare) {
		if (ref.IsOptional() && !Has(ref)) return false;
		org::RangeSpec range;
		const bool whole = !ref.MipRange() && !ref.SliceRange();
		if (const auto& mips = ref.MipRange()) {
			range.mipLower = {org::BoundType::Exact, mips->first};
			range.mipUpper = {org::BoundType::Exact, mips->first + mips->second - 1};
		}
		if (const auto& slices = ref.SliceRange()) {
			range.sliceLower = {org::BoundType::Exact, slices->first};
			range.sliceUpper = {org::BoundType::Exact, slices->first + slices->second - 1};
		}
		if (ref.IsOwned()) {
			const auto use = whole ? declare(ref.Owned()) : declare(org::ResourcePtrAndRange(ref.Owned(), range));
			if (!ref.Name().empty()) NameUse(ref.Name(), use);
			return true;
		}
		const org::ResourceIdentifier identifier{ref.Name()};
		if (whole) declare(identifier);
		else declare(org::ResourceIdentifierAndRange(identifier, range));
		return true;
	}
	template<class Use>
	void NameUse(const std::string& name, const Use& use) {
		if constexpr (std::same_as<Use, org::DeclaredResourceUse>) {
			if (!use.views.empty()) m_native.NameUse(org::ResourceIdentifier{name}, use);
		}
	}
	template<class Fn>
	View ViewOf(const ResourceRef& ref, Fn&& declare) {
		View result;
		Declare(ref, [&](const auto& target) {
			const org::DeclaredResourceUse use = declare(target);
			if (!use.views.empty()) result = View(use.views.front());
			return use;
		});
		return result;
	}
	template<class Fn>
	ResourceToken TokenOf(const ResourceRef& ref, Fn&& declare) {
		ResourceToken result;
		Declare(ref, [&](const auto& target) {
			const org::ResourceBindingToken token = declare(target);
			result = ResourceToken(token);
			return token;
		});
		return result;
	}

	org::PassBuilder& m_native;
	org::RenderGraph* m_graph = nullptr;
	std::vector<detail::EntryClear> m_clears;
	std::vector<std::string> m_interfaceNames;
};

} // namespace org::modules::facade
