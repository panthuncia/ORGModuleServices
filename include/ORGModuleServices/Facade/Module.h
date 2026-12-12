#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rhi.h>

#include "Interfaces/IResourceProvider.h"
#include "Interfaces/IResourceResolver.h"
#include "Render/QueueRegistry.h"
#include "Render/RenderGraph/ModuleBindings.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "Render/RenderGraph/RenderGraphExtension.h"

#include <ORGModuleServices/Facade/Backend.h>
#include <ORGModuleServices/Facade/Pass.h>
#include <ORGModuleServices/Facade/Resources.h>
#include <ORGModuleServices/Facade/Services.h>
#include <ORGModuleServices/Modules/ModuleHost.h>

// A facade module: what it declares about itself (its manifest), what it sets up once per graph, and the passes it adds at
// every graph build. On Backend A, MakeExtension turns it into an IRenderGraphExtension for GraphHost::AddExtension or
// RenderGraph::RegisterExtension. The host's ModuleBindings for that extension then map the module's logical names,
// symbolic anchors and symbolic epochs onto its own.
namespace org::modules::facade {

// The kind of resource an import expects, checked at build.
enum class ImportKind : uint8_t { Any, Buffer, Texture };

// Builds the module's manifest (org::ModuleManifest, ModuleBindings.h).
class ManifestBuilder {
public:
	ManifestBuilder& Name(std::string module) { m_manifest.module = std::move(module); return *this; }
	// A resource the module needs from its host, by its module-local name ("::"-segmented, no dots). A required import that
	// does not resolve fails the build; an optional one leaves PassList::IsBound false.
	ManifestBuilder& Import(std::string logical, bool required = true, ImportKind kind = ImportKind::Any,
		std::optional<rhi::Format> format = std::nullopt) {
		org::ModuleImport entry;
		entry.logical = std::move(logical);
		entry.required = required;
		if (kind == ImportKind::Buffer) entry.kind = org::ResourceKind::Buffer;
		else if (kind == ImportKind::Texture) entry.kind = org::ResourceKind::Texture;
		entry.format = format;
		m_manifest.imports.push_back(std::move(entry));
		return *this;
	}
	ManifestBuilder& OptionalImport(std::string logical) { return Import(std::move(logical), false); }
	// A resource the module makes, by its module-local name. The graph registers the module as its provider unless the host
	// supplies it (ModuleBindings::supplied); the lifetime says who changes its size (org::ResourceLifetime).
	ManifestBuilder& Export(std::string logical, org::ResourceKind kind, org::ResourceLifetime lifetime = org::ResourceLifetime::Frame) {
		m_manifest.exports.push_back({ std::move(logical), kind, lifetime });
		return *this;
	}
	ManifestBuilder& UsesAnchor(std::string anchor) { m_manifest.anchorsUsed.push_back(std::move(anchor)); return *this; }
	ManifestBuilder& ExportsAnchor(std::string anchor) { m_manifest.anchorsExported.push_back(std::move(anchor)); return *this; }
	ManifestBuilder& UsesEpoch(std::string epoch) { m_manifest.epochsUsed.push_back(std::move(epoch)); return *this; }

	bool Empty() const noexcept {
		return m_manifest.module.empty() && m_manifest.imports.empty() && m_manifest.exports.empty() && m_manifest.anchorsUsed.empty()
			&& m_manifest.anchorsExported.empty() && m_manifest.epochsUsed.empty();
	}
	const org::ModuleManifest& Native() const noexcept { return m_manifest; }
	org::ModuleManifest Take() { return std::move(m_manifest); }

private:
	org::ModuleManifest m_manifest;
};

// Where a pass goes: after and before anchors (symbolic anchors the bindings map, or pass names). A value, so one placement
// can be copied and extended for several passes.
class Place {
public:
	Place() = default;
	static Place After(std::string anchor) { Place place; place.m_after.push_back(std::move(anchor)); return place; }
	static Place Before(std::string anchor) { Place place; place.m_before.push_back(std::move(anchor)); return place; }

	Place& AlsoAfter(std::string anchor) { m_after.push_back(std::move(anchor)); return *this; }
	Place& AlsoBefore(std::string anchor) { m_before.push_back(std::move(anchor)); return *this; }
	Place& Priority(int priority) { m_priority = priority; return *this; }

	org::ExternalInsertPoint Native() const {
		org::ExternalInsertPoint point;
		point.priority = m_priority;
		point.after = m_after;
		point.before = m_before;
		return point;
	}

private:
	std::vector<std::string> m_after;
	std::vector<std::string> m_before;
	int m_priority = 0;
};

// One pass PassList added; its placement is set through this. Valid until the PassList call returns.
class PassPlacement {
public:
	PassPlacement(std::vector<org::ExternalPassDesc>& out, size_t index) : m_out(&out), m_index(index) {}

	PassPlacement& At(const Place& place) { Desc().where = place.Native(); return *this; }
	PassPlacement& After(std::string anchor) { Where().after.push_back(std::move(anchor)); return *this; }
	PassPlacement& Before(std::string anchor) { Where().before.push_back(std::move(anchor)); return *this; }
	// The symbolic epoch the pass runs in; the bindings map it to a host epoch.
	PassPlacement& Epoch(std::string symbolic) { Desc().SymbolicEpoch(std::move(symbolic)); return *this; }
	// Only this queue kind, not the scheduler's choice.
	PassPlacement& ForceQueue(Queue queue) { Desc().PreferQueue(ToNative(queue)); return *this; }
	// A queue the module made in Setup (ModuleSetup::CreateQueue).
	PassPlacement& OnQueue(std::string name) { Desc().OnQueue(std::move(name)); return *this; }

	// Backend A.
	org::ExternalPassDesc& Native() { return Desc(); }

private:
	org::ExternalPassDesc& Desc() { return (*m_out)[m_index]; }
	org::ExternalInsertPoint& Where() {
		auto& desc = Desc();
		if (!desc.where) desc.where = org::ExternalInsertPoint{};
		return *desc.where;
	}

	std::vector<org::ExternalPassDesc>* m_out = nullptr;
	size_t m_index = 0;
};

// The passes of one graph build. Module::AddPasses adds them in the order they should keep among themselves.
class PassList {
public:
	PassList(org::RenderGraph& graph, const org::IRenderGraphExtension& extension, std::vector<org::ExternalPassDesc>& out)
		: m_graph(graph), m_extension(extension), m_out(out) {}
	PassList(const PassList&) = delete;
	PassList& operator=(const PassList&) = delete;

	// A pass of class P, made with args, preferring the queue its kind names.
	template<FacadePass P, class... Args>
	PassPlacement Compute(std::string name, Args&&... args) { return Add<P>(Queue::Compute, std::move(name), std::forward<Args>(args)...); }
	template<FacadePass P, class... Args>
	PassPlacement Graphics(std::string name, Args&&... args) { return Add<P>(Queue::Graphics, std::move(name), std::forward<Args>(args)...); }
	template<FacadePass P, class... Args>
	PassPlacement Copy(std::string name, Args&&... args) { return Add<P>(Queue::Copy, std::move(name), std::forward<Args>(args)...); }

	// A pass made of three functions (LambdaPass): declare(Builder&) -> Tokens, prepare(const Tokens&, PrepareContext&) ->
	// Packet, and a record function that captures nothing.
	template<class DeclareFn, class PrepareFn, class RecordFn>
	PassPlacement Lambda(Queue queue, std::string name, DeclareFn declare, PrepareFn prepare, RecordFn record) {
		using Pass = decltype(MakeLambdaPass(std::move(declare), std::move(prepare), record));
		return Add<Pass>(queue, std::move(name), MakeLambdaPass(std::move(declare), std::move(prepare), record));
	}

	// Whether an import the manifest declares resolves in this graph (RenderGraph::IsModuleImportBound).
	bool IsBound(std::string_view logical) const { return m_graph.IsModuleImportBound(m_extension, logical); }
	// The pass that leaves the swapchain image ready to present, or empty.
	const std::string& PresentPass() const noexcept { return m_graph.GetPresentPass(); }

	// Backend A.
	org::RenderGraph& NativeGraph() noexcept { return m_graph; }

private:
	template<class P, class... Args>
	PassPlacement Add(Queue queue, std::string name, Args&&... args) {
		auto pass = std::make_shared<NativePass<P>>(&m_graph, std::forward<Args>(args)...);
		switch (queue) {
		case Queue::Compute: m_out.push_back(org::ExternalPassDesc::Compute(std::move(name), std::move(pass))); break;
		case Queue::Copy: m_out.push_back(org::ExternalPassDesc::Copy(std::move(name), std::move(pass))); break;
		case Queue::Graphics:
		default: m_out.push_back(org::ExternalPassDesc::Render(std::move(name), std::move(pass))); break;
		}
		return PassPlacement(m_out, m_out.size() - 1);
	}

	org::RenderGraph& m_graph;
	const org::IRenderGraphExtension& m_extension;
	std::vector<org::ExternalPassDesc>& m_out;
};

// What a module sets up once for each graph it is added to, before that graph's first frame.
class ModuleSetup {
public:
	ModuleSetup(org::RenderGraph& graph, std::deque<std::string>& queueNames) : m_graph(graph), m_queueNames(queueNames) {}
	ModuleSetup(const ModuleSetup&) = delete;
	ModuleSetup& operator=(const ModuleSetup&) = delete;

	// A queue of the module's own, for PassPlacement::OnQueue. manualOnly: no other pass is scheduled there. Named queues
	// survive rebuilds.
	void CreateQueue(Queue kind, std::string name, bool manualOnly = true) {
		m_queueNames.push_back(std::move(name));
		m_graph.CreateQueue(ToNative(kind), m_queueNames.back().c_str(),
			manualOnly ? org::QueueAutoAssignmentPolicy::ManualOnly : org::QueueAutoAssignmentPolicy::AllowAutomaticScheduling);
	}

	// The size the host renders this graph's frames at (RenderGraph::GetRenderExtent); 0 x 0 when the host gave none.
	org::RenderGraph::RenderExtent RenderExtent() const noexcept { return m_graph.GetRenderExtent(); }

	// Backend A.
	org::RenderGraph& NativeGraph() noexcept { return m_graph; }

private:
	org::RenderGraph& m_graph;
	std::deque<std::string>& m_queueNames;
};

// What a module provides for its manifest's exports in one graph build, before any pass is declared (Module::ProvideExports).
// The graph registers the module as the provider of every export the host does not supply, and asks it for each by its
// logical name. An export the module does not provide here fails the build naming it, unless the host supplies it.
class ExportSetup {
public:
	ExportSetup(org::RenderGraph& graph, std::unordered_map<std::string, std::shared_ptr<org::Resource>>& resources,
		std::unordered_map<std::string, std::shared_ptr<org::IResourceResolver>>& resolvers)
		: m_graph(graph), m_resources(resources), m_resolvers(resolvers) {}
	ExportSetup(const ExportSetup&) = delete;
	ExportSetup& operator=(const ExportSetup&) = delete;

	// The build's render extent (RenderGraph::GetRenderExtent): what Frame exports are sized from. 0 x 0 when the host gave none.
	org::RenderGraph::RenderExtent RenderExtent() const noexcept { return m_graph.GetRenderExtent(); }
	// The resource for an export, by its logical name. A Frame export is made for the extent; a Persistent one is kept by the
	// module across builds (the same object each build).
	void Provide(std::string logical, const OwnedResource& resource) { Provide(std::move(logical), resource.Native()); }
	void Provide(std::string logical, std::shared_ptr<org::Resource> resource) { m_resources[std::move(logical)] = std::move(resource); }
	// A resolver for a Published export: frames bind the version each accepted (IModulePublicationService::Resolver).
	void ProvideResolver(std::string logical, std::shared_ptr<org::IResourceResolver> resolver) {
		m_resolvers[std::move(logical)] = std::move(resolver);
	}

	// Backend A.
	org::RenderGraph& NativeGraph() noexcept { return m_graph; }

private:
	org::RenderGraph& m_graph;
	std::unordered_map<std::string, std::shared_ptr<org::Resource>>& m_resources;
	std::unordered_map<std::string, std::shared_ptr<org::IResourceResolver>>& m_resolvers;
};

// A module. Derive from it and add passes in AddPasses. One module object serves every extension instance MakeExtension's
// factory makes (a host may build one graph per epoch), so Setup, AddPasses and Teardown run once per graph.
class Module {
public:
	explicit Module(org::modules::IModuleHost* host) : m_services(host) {}
	virtual ~Module() = default;
	Module(const Module&) = delete;
	Module& operator=(const Module&) = delete;

	// The manifest: name, imports, anchors and epochs. Called when an extension instance is made.
	virtual void Describe(ManifestBuilder& manifest) { (void)manifest; }
	// Once per graph build, before its passes are declared: the resources for the manifest's exports.
	virtual void ProvideExports(ExportSetup& exports) { (void)exports; }
	// Once per graph, before its first frame: queues, resources the module makes once.
	virtual void Setup(ModuleSetup& setup) { (void)setup; }
	// At every build of a graph.
	virtual void AddPasses(PassList& passes) = 0;
	// After each execution of a graph, on the thread that executed it.
	virtual void AfterGraph() {}
	// When a graph tears down.
	virtual void Teardown() {}

	const Services& GetServices() const noexcept { return m_services; }

	// Holds a registration (a command, a panel, a setting subscription) until the module goes.
	void Keep(Registration registration) {
		std::scoped_lock lock(m_mutex);
		m_registrations.push_back(std::move(registration));
	}

	// Asks the host to build its graphs again, so AddPasses runs again. Does nothing when the host gave no way to
	// (SetRebuildRequest). Any thread.
	void RequestRebuild() const {
		std::function<void()> request;
		{
			std::scoped_lock lock(m_mutex);
			request = m_rebuild;
		}
		if (request) request();
	}
	// The host's: how RequestRebuild reaches it (GraphHost::RequestRebuild on Backend A).
	void SetRebuildRequest(std::function<void()> request) {
		std::scoped_lock lock(m_mutex);
		m_rebuild = std::move(request);
	}

private:
	Services m_services;
	mutable std::mutex m_mutex;
	std::vector<Registration> m_registrations;
	std::function<void()> m_rebuild;
};

// Backend A: a module as a graph extension, and the provider of its exports (ProvideExports).
class NativeModuleExtension final : public org::IRenderGraphExtension, public org::IResourceProvider {
public:
	explicit NativeModuleExtension(std::shared_ptr<Module> module) : m_module(std::move(module)) {
		ManifestBuilder manifest;
		m_module->Describe(manifest);
		if (!manifest.Empty()) m_manifest = manifest.Take();
	}

	const org::ModuleManifest* GetManifest() const override { return m_manifest ? &*m_manifest : nullptr; }

	// Before the graph registers this extension as its exports' provider (RenderGraph::PrepareExtensionsForBuild).
	void PrepareForBuild(org::RenderGraph& graph) override {
		m_resources.clear();
		m_resolvers.clear();
		ExportSetup exports(graph, m_resources, m_resolvers);
		m_module->ProvideExports(exports);
	}
	std::shared_ptr<org::Resource> ProvideResource(org::ResourceIdentifier const& key) override {
		const auto found = m_resources.find(key.ToString());
		return found == m_resources.end() ? nullptr : found->second;
	}
	std::vector<org::ResourceIdentifier> GetSupportedKeys() override {
		std::vector<org::ResourceIdentifier> keys;
		for (const auto& [name, resource] : m_resources)
			if (resource) keys.emplace_back(name);
		return keys;
	}
	std::shared_ptr<org::IResourceResolver> ProvideResolver(org::ResourceIdentifier const& key) override {
		const auto found = m_resolvers.find(key.ToString());
		return found == m_resolvers.end() ? nullptr : found->second;
	}
	std::vector<org::ResourceIdentifier> GetSupportedResolverKeys() override {
		std::vector<org::ResourceIdentifier> keys;
		for (const auto& [name, resolver] : m_resolvers)
			if (resolver) keys.emplace_back(name);
		return keys;
	}

	void Initialize(org::RenderGraph& graph) override {
		ModuleSetup setup(graph, m_queueNames);
		m_module->Setup(setup);
	}
	void Shutdown(org::RenderGraph& graph) override {
		(void)graph;
		m_module->Teardown();
	}
	void GatherStructuralPasses(org::RenderGraph& graph, std::vector<org::ExternalPassDesc>& out) override {
		PassList passes(graph, *this, out);
		m_module->AddPasses(passes);
	}
	void AfterExecute(org::RenderGraph& graph) override {
		(void)graph;
		m_module->AfterGraph();
	}

	Module& GetModule() noexcept { return *m_module; }

private:
	std::shared_ptr<Module> m_module;
	std::optional<org::ModuleManifest> m_manifest;
	std::deque<std::string> m_queueNames;  // CreateQueue keeps the name pointers it is given
	std::unordered_map<std::string, std::shared_ptr<org::Resource>> m_resources;            // this build's exports
	std::unordered_map<std::string, std::shared_ptr<org::IResourceResolver>> m_resolvers;  // this build's Published exports
};

inline std::unique_ptr<org::IRenderGraphExtension> MakeExtension(std::shared_ptr<Module> module) {
	return std::make_unique<NativeModuleExtension>(std::move(module));
}

// For GraphHost::AddExtension: each call makes an extension instance over the same module.
inline std::function<std::unique_ptr<org::IRenderGraphExtension>()> ExtensionFactory(std::shared_ptr<Module> module) {
	return [module = std::move(module)]() { return MakeExtension(module); };
}

} // namespace org::modules::facade
