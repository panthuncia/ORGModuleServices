#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <rhi.h>

#include "Render/ResourceUseDeclaration.h"
#include "Resources/Buffers/Buffer.h"
#include "Resources/PixelBuffer.h"
#include "Resources/Resource.h"
#include "Resources/TextureDescription.h"

#include <ORGModuleServices/Facade/Backend.h>

// Resources as a facade module names them, and the tokens a pass's declaration returns for them.
//
// A pass names a resource with a ResourceRef: a name (a module import such as "HairIn::SceneColor", or a name the module
// owns), or a resource the module made (OwnedResource). Names go through the module's bindings, as every graph lookup does.
// Declaring a ResourceRef returns a token. Record turns the token into what the commands need (Recorder::Index for a
// view's bindless index). Tokens are values: copy them into the pass's token struct.
namespace org::modules::facade {

// A view a pass declared: shader resource, unordered access, constant buffer, render target or depth. Empty when the
// resource was optional and absent; Recorder::Index then gives UINT32_MAX, which OptionalResourceDescriptorIndex also reads.
class View {
public:
	View() = default;
	explicit operator bool() const noexcept { return m_valid; }

	// Backend A.
	explicit View(org::DeclaredViewToken token) : m_token(std::move(token)), m_valid(true) {}
	const org::DeclaredViewToken& Native() const noexcept { return m_token; }

private:
	org::DeclaredViewToken m_token;
	bool m_valid = false;
};

// A resource a pass declared without a shader view: a copy source or destination, indirect arguments. Also what a view's
// resource is (ResourceOf).
class ResourceToken {
public:
	ResourceToken() = default;
	explicit operator bool() const noexcept { return m_valid; }

	// Backend A.
	explicit ResourceToken(org::ResourceBindingToken token) : m_token(token), m_valid(true) {}
	const org::ResourceBindingToken& Native() const noexcept { return m_token; }

private:
	org::ResourceBindingToken m_token{};
	bool m_valid = false;
};

inline ResourceToken ResourceOf(const View& view) {
	return view ? ResourceToken(view.Native().Resource()) : ResourceToken{};
}

// An unordered-access resource the pass clears itself (Recorder::Clear): its shader-visible view and the CPU-side view the
// clear needs.
struct ClearView {
	View shaderVisible;
	View cpuVisible;
	explicit operator bool() const noexcept { return static_cast<bool>(shaderVisible); }
};

// The ways a module-owned resource may be used. Views are made for the ones listed.
enum class Usage : uint32_t {
	None = 0,
	ShaderResource = 1u << 0,
	ConstantBuffer = 1u << 1,
	UnorderedAccess = 1u << 2,
	RenderTarget = 1u << 3,
	DepthStencil = 1u << 4,
	CopySource = 1u << 5,
	CopyDestination = 1u << 6,
	IndirectArgument = 1u << 7,
};
constexpr Usage operator|(Usage a, Usage b) noexcept { return static_cast<Usage>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b)); }
constexpr bool HasUsage(Usage set, Usage bit) noexcept { return (static_cast<uint32_t>(set) & static_cast<uint32_t>(bit)) != 0; }

enum class Heap : uint8_t { DeviceLocal, Upload, Readback };

// A buffer the module owns. Without a structure stride it gets raw views; with one, structured views. Views cover the whole
// buffer. The name is the module's own ("Sample::Source"). Shaders can read the buffer by it through
// ResourceDescriptorIndex, because every declaration of the buffer names its use so.
struct BufferDesc {
	std::string name;
	uint64_t byteSize = 0;
	uint32_t structureStride = 0;
	Usage usage = Usage::ShaderResource | Usage::UnorderedAccess;
	Heap heap = Heap::DeviceLocal;
};

// A 2D texture (or 2D texture array) the module owns. A transient one with allowAlias may share memory with resources whose
// lifetimes do not overlap.
struct TextureDesc {
	std::string name;
	rhi::Format format = rhi::Format::Unknown;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t arraySize = 1;
	uint32_t mipLevels = 1;
	uint32_t sampleCount = 1;
	Usage usage = Usage::ShaderResource | Usage::UnorderedAccess;
	bool transient = false;
	bool allowAlias = false;
};

// A resource the module made. It keeps its contents for as long as the module holds it. Make it once (for example in
// Module::Setup) and declare it in each pass that uses it. Copies share the resource.
class OwnedResource {
public:
	OwnedResource() = default;

	// The same views ORG's contributor host makes for a contributor's DeclareResource (ContributorHost.cpp), so a module
	// moved between the backends sees the same resource.
	static OwnedResource CreateBuffer(const BufferDesc& desc) {
		if (desc.byteSize == 0) throw std::invalid_argument("OwnedResource: buffer '" + desc.name + "' has no size");
		const bool unordered = HasUsage(desc.usage, Usage::UnorderedAccess);
		const auto heap = desc.heap == Heap::Upload ? rhi::HeapType::Upload
			: desc.heap == Heap::Readback ? rhi::HeapType::Readback : rhi::HeapType::DeviceLocal;
		auto buffer = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Persistent, heap, desc.byteSize, unordered);
		const bool structured = desc.structureStride != 0;
		const uint32_t elements = static_cast<uint32_t>(desc.byteSize / (structured ? desc.structureStride : 4u));
		org::BufferBase::DescriptorRequirements views{};
		views.createSRV = HasUsage(desc.usage, Usage::ShaderResource);
		views.srvDesc = {.dimension = rhi::SrvDim::Buffer, .formatOverride = structured ? rhi::Format::Unknown : rhi::Format::R32_Typeless,
			.buffer = {.kind = structured ? rhi::BufferViewKind::Structured : rhi::BufferViewKind::Raw, .firstElement = 0,
				.numElements = elements, .structureByteStride = desc.structureStride}};
		views.createUAV = unordered;
		views.createNonShaderVisibleUAV = unordered;
		views.uavDesc = {.dimension = rhi::UavDim::Buffer, .formatOverride = structured ? rhi::Format::Unknown : rhi::Format::R32_Typeless,
			.buffer = {.kind = structured ? rhi::BufferViewKind::Structured : rhi::BufferViewKind::Raw, .firstElement = 0,
				.numElements = elements, .structureByteStride = desc.structureStride}};
		views.createCBV = HasUsage(desc.usage, Usage::ConstantBuffer);
		views.cbvDesc = {0, static_cast<uint32_t>(desc.byteSize)};
		buffer->SetDescriptorRequirements(views);
		if (!desc.name.empty()) buffer->SetName(desc.name);
		OwnedResource result;
		result.m_name = desc.name;
		result.m_resource = std::move(buffer);
		return result;
	}

	static OwnedResource CreateTexture(const TextureDesc& desc) {
		if (!desc.width || !desc.height) throw std::invalid_argument("OwnedResource: texture '" + desc.name + "' has no extent");
		const bool unordered = HasUsage(desc.usage, Usage::UnorderedAccess);
		org::TextureDescription texture;
		texture.contentLifetime = desc.transient ? rhi::ContentLifetime::Transient : rhi::ContentLifetime::Persistent;
		texture.format = desc.format;
		texture.channels = 4;
		texture.arraySize = (std::max)(1u, desc.arraySize);
		texture.isArray = texture.arraySize > 1;
		texture.sampleCount = static_cast<uint8_t>((std::max)(1u, desc.sampleCount));
		texture.hasSRV = HasUsage(desc.usage, Usage::ShaderResource);
		texture.hasUAV = unordered;
		texture.hasNonShaderVisibleUAV = unordered;
		texture.hasRTV = HasUsage(desc.usage, Usage::RenderTarget);
		texture.hasDSV = HasUsage(desc.usage, Usage::DepthStencil);
		texture.srvFormat = texture.uavFormat = texture.rtvFormat = texture.dsvFormat = texture.format;
		texture.allowAlias = desc.transient && desc.allowAlias;
		for (uint32_t mip = 0; mip < (std::max)(1u, desc.mipLevels); ++mip)
			texture.imageDimensions.push_back({(std::max)(1u, desc.width >> mip), (std::max)(1u, desc.height >> mip), 0, 0});
		auto pixels = org::PixelBuffer::CreateSharedUnmaterialized(texture);
		if (!desc.name.empty()) pixels->SetName(desc.name);
		OwnedResource result;
		result.m_name = desc.name;
		result.m_resource = std::move(pixels);
		return result;
	}

	explicit operator bool() const noexcept { return static_cast<bool>(m_resource); }
	const std::string& Name() const noexcept { return m_name; }

	// Backend A. Wraps a resource the module made with ORG directly (hair's growable buffers). name, when given, is the
	// module's name for it, as for a created one.
	template<class T>
		requires std::derived_from<T, org::Resource>
	static OwnedResource Adopt(std::shared_ptr<T> resource, std::string name = {}) {
		OwnedResource result;
		result.m_name = std::move(name);
		result.m_resource = std::move(resource);
		return result;
	}
	const std::shared_ptr<org::Resource>& Native() const noexcept { return m_resource; }

private:
	std::string m_name;
	std::shared_ptr<org::Resource> m_resource;
};

// What a pass declares: a resource by name or one the module owns, with the part of it and the view to take.
// The modifiers return the reference, so they chain on a temporary: builder.Read(ResourceRef("HairIn::Depth").Optional()).
class ResourceRef {
public:
	// By name: a module import or a name the module owns. The module's bindings translate it.
	ResourceRef(std::string_view name) : m_name(name) {}
	ResourceRef(const char* name) : m_name(name ? name : "") {}
	ResourceRef(const std::string& name) : m_name(name) {}
	ResourceRef(const OwnedResource& owned) : m_name(owned.Name()), m_owned(owned.Native()) {}
	// Backend A: a resource the module holds as an ORG resource (OwnedResource::Adopt without the wrapper).
	template<class T>
		requires std::derived_from<T, org::Resource>
	ResourceRef(const std::shared_ptr<T>& resource) : m_owned(resource) {}

	// An optional resource: when the graph does not have it, the declaration is skipped and the token is empty.
	ResourceRef& Optional() noexcept { m_optional = true; return *this; }
	// A range of mips or array slices instead of the whole resource. The view starts at the range's first mip and slice,
	// unless ViewAt sets another.
	ResourceRef& Mips(uint32_t first, uint32_t count) noexcept { m_mips = {first, count}; return *this; }
	ResourceRef& Slices(uint32_t first, uint32_t count) noexcept { m_slices = {first, count}; return *this; }
	ResourceRef& ViewAt(uint32_t mip, uint32_t slice = 0) noexcept { m_viewMip = mip; m_viewSlice = slice; return *this; }
	// A view type other than the resource's default: an ORG SRVViewType or UAVViewType value, such as a whole
	// Texture2DArray view of an array.
	ResourceRef& ViewType(uint32_t variant) noexcept { m_variant = variant; return *this; }

	const std::string& Name() const noexcept { return m_name; }
	bool IsOptional() const noexcept { return m_optional; }
	bool IsOwned() const noexcept { return static_cast<bool>(m_owned); }
	const std::optional<std::pair<uint32_t, uint32_t>>& MipRange() const noexcept { return m_mips; }
	const std::optional<std::pair<uint32_t, uint32_t>>& SliceRange() const noexcept { return m_slices; }
	uint32_t Variant() const noexcept { return m_variant; }
	uint32_t ViewMip() const noexcept { return m_viewMip ? *m_viewMip : (m_mips ? m_mips->first : 0u); }
	uint32_t ViewSlice() const noexcept { return m_viewSlice ? *m_viewSlice : (m_slices ? m_slices->first : 0u); }
	const std::shared_ptr<org::Resource>& Owned() const noexcept { return m_owned; }

private:
	std::string m_name;
	std::shared_ptr<org::Resource> m_owned;
	bool m_optional = false;
	std::optional<std::pair<uint32_t, uint32_t>> m_mips;
	std::optional<std::pair<uint32_t, uint32_t>> m_slices;
	std::optional<uint32_t> m_viewMip;
	std::optional<uint32_t> m_viewSlice;
	uint32_t m_variant = UINT32_MAX;
};

// A required import by its module-local name.
inline ResourceRef Import(std::string_view logical) { return ResourceRef(logical); }
// An optional import: absent, the declaration is skipped and the token is empty.
inline ResourceRef OptionalImport(std::string_view logical) {
	ResourceRef ref(logical);
	ref.Optional();
	return ref;
}

} // namespace org::modules::facade
