#pragma once

// The org-module facade: one C++ API for writing a render graph module, header-only. Include this and write against
// org::modules::facade. docs/module-facade.md describes the API and what a second backend (ORG's C ABI) would need.
//
// - Backend.h: backend selection, Queue, Pipeline and CommandSignature.
// - Resources.h: ResourceRef, OwnedResource, and the tokens View, ResourceToken and ClearView.
// - Builder.h: a pass's declaration.
// - Recorder.h: a pass's recording.
// - Services.h: the host's services.
// - Pass.h: the pass shape, PrepareContext, UpdateContext, LambdaPass and the native pass adapter.
// - Module.h: ManifestBuilder, Place, PassList, ModuleSetup, Module and MakeExtension.

#include <cstdint>

#include <ORGModuleServices/Facade/Backend.h>
#include <ORGModuleServices/Facade/Builder.h>
#include <ORGModuleServices/Facade/Module.h>
#include <ORGModuleServices/Facade/Pass.h>
#include <ORGModuleServices/Facade/Recorder.h>
#include <ORGModuleServices/Facade/Resources.h>
#include <ORGModuleServices/Facade/Services.h>

namespace org::modules::facade {
inline constexpr uint32_t kFacadeVersion = 1;
} // namespace org::modules::facade
