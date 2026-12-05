#pragma once

#include <cstdint>

#include "Render/QueueKind.h"

#include <ORGModuleServices/Modules/ModulePipelineService.h>

// The module facade (OrgModule.h) is one C++ API for writing a render graph module. It can compile onto two backends:
// - Backend A, native: straight onto IRenderGraphExtension and TypedRenderGraphPass, in the host's process and ORG build.
// - Backend B, C ABI: onto ORG's contributor ABI (OpenRenderGraph/ContributorAPI.h), so a module DLL loads into any host
//   that exports ORG_GetRenderGraphAPI.
// Only Backend A exists. docs/module-facade.md lists what Backend B needs, in the facade and in the C ABI.
//
// Module code that should stay portable to Backend B uses only the facade's types. Every type has a Native() accessor for
// Backend A; code that calls one is tied to Backend A.
#define ORG_MODULE_FACADE_BACKEND_NATIVE 1
#define ORG_MODULE_FACADE_BACKEND_C_ABI 2

#ifndef ORG_MODULE_FACADE_BACKEND
#define ORG_MODULE_FACADE_BACKEND ORG_MODULE_FACADE_BACKEND_NATIVE
#endif

#if ORG_MODULE_FACADE_BACKEND != ORG_MODULE_FACADE_BACKEND_NATIVE
#error "ORGModuleServices facade: only the native backend exists. Backend B (the C ABI) is not implemented; see docs/module-facade.md."
#endif

namespace org::modules::facade {

inline constexpr bool kNativeBackend = ORG_MODULE_FACADE_BACKEND == ORG_MODULE_FACADE_BACKEND_NATIVE;

// A pipeline and a command signature declared through the host's module pipeline service (Services::ComputePipeline).
using Pipeline = org::modules::ModulePipeline;
using CommandSignature = org::modules::ModuleCommandSignature;

// The queue a pass runs on. The C ABI names the same three (ORGQueueAssignment).
enum class Queue : uint8_t { Graphics, Compute, Copy };

inline org::QueueKind ToNative(Queue queue) noexcept {
	switch (queue) {
	case Queue::Compute: return org::QueueKind::Compute;
	case Queue::Copy: return org::QueueKind::Copy;
	case Queue::Graphics:
	default: return org::QueueKind::Graphics;
	}
}

} // namespace org::modules::facade
