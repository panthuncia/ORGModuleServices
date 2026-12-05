#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>

#include <rhi.h>

#include "Render/PreparedPass.h"

#include <ORGModuleServices/Facade/Backend.h>
#include <ORGModuleServices/Facade/Builder.h>
#include <ORGModuleServices/Facade/Resources.h>
#include <ORGModuleServices/Modules/ModulePipelineService.h>
#include <ORGModuleServices/Modules/ModuleRootAbi.h>
#include <ORGModuleServices/Modules/RecordHelpers.h>

// What a facade pass's static Record records with. It wraps the pass's record context and records the same commands as
// OMS's record helpers (Modules/RecordHelpers.h), on the module shader ABI v1: a pipeline bind fills the pipeline's
// ResourceDescriptorIndex slots (b5) from the pass's declarations, and Constants go to b4.
//
// Record runs on a recording thread, possibly more than once for one packet (a kept recording). It reads only its
// arguments: the pass's tokens, its packet, and this recorder.
namespace org::modules::facade {

// The 48 root constants (b4) a module pipeline reads as UintRootConstant0..47.
using Constants = org::modules::record::MiscConstants;

// A color attachment for BeginRendering. clear: cleared to clearValue when the pass begins, else loaded.
struct ColorTarget {
	View view;
	bool clear = false;
	std::array<float, 4> clearValue{0.0f, 0.0f, 0.0f, 0.0f};
	rhi::Format format = rhi::Format::Unknown;
};

struct DepthTarget {
	View view;
	bool clear = false;
	float clearDepth = 0.0f;
	uint8_t clearStencil = 0;
	bool readOnly = false;
	rhi::Format format = rhi::Format::Unknown;
};

struct RenderingDesc {
	std::span<const ColorTarget> colors;
	const DepthTarget* depth = nullptr;
	uint32_t width = 0;
	uint32_t height = 0;
	const char* debugName = nullptr;
};

class Recorder {
public:
	static constexpr uint32_t kMaxColorTargets = 8;

	explicit Recorder(org::RecordingContext& native) : m_native(native) {}
	Recorder(const Recorder&) = delete;
	Recorder& operator=(const Recorder&) = delete;

	// A declared view's bindless index this frame. UINT32_MAX for an empty view (an optional resource that was absent).
	uint32_t Index(const View& view) const {
		return view ? m_native.Index(view.Native()) : UINT32_MAX;
	}

	void BindCompute(const Pipeline& pipeline) { m_native.BindComputePipeline(pipeline.Bound()); }
	void BindGraphics(const Pipeline& pipeline) { m_native.BindGraphicsPipeline(pipeline.Bound()); }
	// To b4 of the last bound pipeline.
	void PushConstants(const Constants& constants) { org::modules::record::PushMiscConstants(m_native, constants); }
	void PushConstants(std::span<const uint32_t> values, uint32_t firstConstant = 0) {
		m_native.PushConstants(org::modules::abi::MiscUintRootSignatureIndex, values, firstConstant);
	}

	// Bind, push the constants and dispatch. Zero groups records nothing.
	void Dispatch(const Pipeline& pipeline, const Constants& constants, uint32_t groupsX, uint32_t groupsY = 1, uint32_t groupsZ = 1) {
		org::modules::record::DispatchCompute(m_native, pipeline, constants, groupsX, groupsY, groupsZ);
	}
	// Bind, push the constants and execute indirect dispatches from a buffer declared with IndirectArguments.
	void DispatchIndirect(const Pipeline& pipeline, const Constants& constants, const CommandSignature& signature,
		const ResourceToken& arguments, uint64_t argumentOffset = 0, uint32_t maxCommandCount = 1,
		const ResourceToken& count = {}, uint64_t countOffset = 0) {
		org::modules::record::DispatchComputeIndirect(m_native, pipeline, constants, signature, arguments.Native(), argumentOffset,
			maxCommandCount, count ? std::optional<org::ResourceBindingToken>(count.Native()) : std::nullopt, countOffset);
	}
	// Indirect commands with the bound pipeline (graphics or compute).
	void ExecuteIndirect(const CommandSignature& signature, const ResourceToken& arguments, uint64_t argumentOffset = 0,
		uint32_t maxCommandCount = 1, const ResourceToken& count = {}, uint64_t countOffset = 0) {
		m_native.ExecuteIndirect(signature.Primary(), arguments.Native(), argumentOffset, maxCommandCount,
			count ? std::optional<org::ResourceBindingToken>(count.Native()) : std::nullopt, countOffset);
	}

	// A render pass over attachments the pass declared (RenderTarget, DepthWrite, DepthRead). Draws and DispatchMesh go
	// between BeginRendering and EndRendering.
	void BeginRendering(const RenderingDesc& desc) {
		if (desc.colors.size() > kMaxColorTargets) throw std::invalid_argument("Recorder: more than 8 color targets");
		std::array<rhi::ColorAttachment, kMaxColorTargets> colors{};
		uint32_t colorCount = 0;
		for (const auto& target : desc.colors) {
			auto& color = colors[colorCount++];
			color.rtv = m_native.View(target.view.Native());
			color.resource = m_native.Resolve(target.view.Native()).GetHandle();
			color.loadOp = target.clear ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
			color.storeOp = rhi::StoreOp::Store;
			color.clear.type = rhi::ClearValueType::Color;
			color.clear.format = target.format;
			for (size_t i = 0; i < 4; ++i) color.clear.rgba[i] = target.clearValue[i];
		}
		rhi::DepthAttachment depth{};
		rhi::PassBeginInfo begin{};
		begin.colors = {colors.data(), colorCount};
		if (desc.depth) {
			depth.dsv = m_native.View(desc.depth->view.Native());
			depth.depthLoad = desc.depth->clear ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
			depth.readOnly = desc.depth->readOnly;
			depth.depthStore = desc.depth->readOnly ? rhi::StoreOp::DontCare : rhi::StoreOp::Store;
			depth.clear.type = rhi::ClearValueType::DepthStencil;
			depth.clear.format = desc.depth->format;
			depth.clear.depthStencil.depth = desc.depth->clearDepth;
			depth.clear.depthStencil.stencil = desc.depth->clearStencil;
			begin.depth = &depth;
		}
		begin.width = desc.width;
		begin.height = desc.height;
		begin.debugName = desc.debugName;
		m_native.Commands().BeginPass(begin);
	}
	void EndRendering() { m_native.Commands().EndPass(); }

	// Bind a mesh-shader pipeline, push the constants and dispatch mesh groups. Inside BeginRendering.
	void DispatchMesh(const Pipeline& pipeline, const Constants& constants, uint32_t groupsX, uint32_t groupsY = 1, uint32_t groupsZ = 1) {
		if (!groupsX || !groupsY || !groupsZ) return;
		m_native.BindGraphicsPipeline(pipeline.Bound());
		PushConstants(constants);
		m_native.Commands().DispatchMesh(groupsX, groupsY, groupsZ);
	}
	// One full-screen triangle into a render target the pass declared. Begins and ends its own render pass.
	void DrawFullscreen(const Pipeline& pipeline, const Constants& constants, const View& target, uint32_t width, uint32_t height,
		const char* debugName = nullptr) {
		const auto color = org::modules::record::ColorTarget(m_native, target.Native());
		org::modules::record::DrawFullscreen(m_native, pipeline, constants, color, width, height, debugName);
	}

	// Clears a resource declared with Builder::Clearable.
	void Clear(const ClearView& view, uint32_t value) {
		if (view) org::modules::record::ClearUavUint(m_native, view.shaderVisible.Native(), view.cpuVisible.Native(), value);
	}
	void Clear(const ClearView& view, float value) {
		if (view) org::modules::record::ClearUavFloat(m_native, view.shaderVisible.Native(), view.cpuVisible.Native(), value);
	}

	// A full unordered-access barrier between dispatches.
	void UavBarrier() { m_native.UavBarrier(); }

	// Copies bytes between buffers declared with CopySource and CopyDestination.
	void CopyBuffer(const ResourceToken& destination, uint64_t destinationOffset, const ResourceToken& source, uint64_t sourceOffset,
		uint64_t byteCount) {
		m_native.Commands().CopyBufferRegion(m_native.Resolve(destination.Native()).GetHandle(), destinationOffset,
			m_native.Resolve(source.Native()).GetHandle(), sourceOffset, byteCount);
	}

	// Backend A.
	org::RecordingContext& Native() noexcept { return m_native; }

	// The pass adapter's: a clear Builder::ClearOnEntry asked for.
	void RecordEntryClear(const detail::EntryClear& clear) {
		rhi::UavClearInfo info{};
		info.shaderVisible = m_native.View(clear.shaderVisible);
		info.cpuVisible = m_native.View(clear.cpuVisible);
		info.resource = m_native.Resolve(clear.shaderVisible);
		if (clear.integer) m_native.Commands().ClearUavUint(info, rhi::UavClearUint(clear.uintValue));
		else m_native.Commands().ClearUavFloat(info, rhi::UavClearFloat(clear.floatValue));
	}

private:
	org::RecordingContext& m_native;
};

// Ends the render pass BeginRendering began when it goes out of scope.
class RenderingScope {
public:
	RenderingScope(Recorder& recorder, const RenderingDesc& desc) : m_recorder(recorder) { m_recorder.BeginRendering(desc); }
	~RenderingScope() { m_recorder.EndRendering(); }
	RenderingScope(const RenderingScope&) = delete;
	RenderingScope& operator=(const RenderingScope&) = delete;

private:
	Recorder& m_recorder;
};

} // namespace org::modules::facade
