// ORG's contributor sample (OpenRenderGraph/samples/ContributorSample.cpp) on the module facade's native backend.
//
// The module owns two buffers and adds two passes to the graph. The first clears its source buffer to 7, as the C sample's
// UNORDERED_ACCESS_CLEAR access does. The second copies the source into the destination. The module counts each packet
// through its lifecycle (prepared, recorded, submitted, completed, abandoned, destroyed). After a number of frames it stops
// adding passes and asks the host to rebuild, which is what unregistering does on the C ABI. It reports its counts through a
// command and takes the frame count from a setting.
//
// What changed from the C sample:
// - The C sample registers through ORG_GetRenderGraphAPI from a DLL. This module is an extension the host adds
//   (facade::ExtensionFactory for GraphHost::AddExtension). Its rebuild request is the host's (Module::SetRebuildRequest).
// - Generations: the native graph has none to report, so the module counts its builds instead.
// - Names: module-owned names are "::"-segmented ("Sample::Source") as ORG module names are, not the C ABI's dotted ids.
// - Accesses: no binding numbers and no structSize. A declaration returns tokens, and the copy's Record reads them.
//
// main() runs without a device. It checks the module's manifest, its services through the default module host, and the
// shapes of its passes (static_asserts, and the adapter's members instantiated but not run). Running the passes takes a
// graph; a host that wants to see them run adds facade::ExtensionFactory(module) to its GraphHost.
#include <ORGModuleServices/Facade/OrgModule.h>
#include <ORGModuleServices/Modules/CommandService.h>
#include <ORGModuleServices/Modules/DefaultModuleHost.h>
#include <ORGModuleServices/Modules/SettingsService.h>

#include "Render/RenderGraph/ModuleBindings.h"

#include <atomic>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace sample {

namespace facade = org::modules::facade;

constexpr uint64_t kBytes = 4096;

struct Options {
	std::string epoch;            // the symbolic epoch the passes run in; empty: every epoch
	uint32_t unregisterAfter = 0; // frames before the module stops adding passes; 0: never
	std::string logPath;          // empty: no log
};

// What the module, its passes and its packets share.
struct State {
	Options options;
	facade::OwnedResource source;
	facade::OwnedResource destination;
	std::atomic<uint32_t> prepared{0}, recorded{0}, submitted{0}, completed{0}, abandoned{0}, destroyed{0}, builds{0};
	std::atomic<uint32_t> unregisterAfter{0};
	std::atomic<bool> unregistering{false};
	std::mutex mutex;
	std::function<void()> onUnregister;  // the module's rebuild request; cleared when the module goes

	void Log(const std::string& line) {
		std::scoped_lock lock(mutex);
		if (options.logPath.empty()) return;
		std::ofstream file(options.logPath, std::ios::app);
		file << line << '\n';
	}
	std::string Counts() const {
		return "\"prepared\":" + std::to_string(prepared.load()) + ",\"recorded\":" + std::to_string(recorded.load())
			+ ",\"submitted\":" + std::to_string(submitted.load()) + ",\"completed\":" + std::to_string(completed.load())
			+ ",\"abandoned\":" + std::to_string(abandoned.load()) + ",\"destroyed\":" + std::to_string(destroyed.load())
			+ ",\"builds\":" + std::to_string(builds.load());
	}
	void Unregister() {
		std::function<void()> request;
		{
			std::scoped_lock lock(mutex);
			request = onUnregister;
		}
		if (request) request();
	}
};

// One packet's part of the counts. It is destroyed when the last thing holding the packet lets go: the packet itself and its
// lifecycle callbacks.
struct PacketLife {
	std::shared_ptr<State> state;
	~PacketLife() {
		if (state) state->destroyed.fetch_add(1);
	}
};

struct Packet {
	std::shared_ptr<PacketLife> life;
};

Packet PreparePacket(const std::shared_ptr<State>& state, facade::PrepareContext& context) {
	auto life = std::make_shared<PacketLife>();
	life->state = state;
	context.Track(life, facade::PrepareContext::PacketEvents<PacketLife>{
		[](PacketLife& packet, uint64_t) { packet.state->submitted.fetch_add(1); },
		[](PacketLife& packet, uint64_t) { packet.state->completed.fetch_add(1); },
		[](PacketLife& packet) { packet.state->abandoned.fetch_add(1); }});
	const auto count = state->prepared.fetch_add(1) + 1;
	// Two packets a frame. Any thread may ask for the rebuild.
	const uint32_t frames = state->unregisterAfter.load();
	if (frames && count == 2 * frames && !state->unregistering.exchange(true)) {
		state->Log("unregistering: {" + state->Counts() + "}");
		state->Unregister();
	}
	return Packet{std::move(life)};
}

// Clears the source buffer to 7 before Record runs (Builder::ClearOnEntry). It has no tokens: Record needs none.
class ClearPass {
public:
	explicit ClearPass(std::shared_ptr<State> state) : m_state(std::move(state)) {}

	void Declare(facade::Builder& builder) { builder.ClearOnEntry(m_state->source, 7u); }
	Packet Prepare(facade::PrepareContext& context) { return PreparePacket(m_state, context); }
	static void Record(const Packet& packet, facade::Recorder&) { packet.life->state->recorded.fetch_add(1); }

private:
	std::shared_ptr<State> m_state;
};

struct CopyTokens {
	facade::ResourceToken source;
	facade::ResourceToken destination;
};

// Copies the source buffer into the destination.
class CopyPass {
public:
	explicit CopyPass(std::shared_ptr<State> state) : m_state(std::move(state)) {}

	CopyTokens Declare(facade::Builder& builder) {
		return {builder.CopySource(m_state->source), builder.CopyDestination(m_state->destination)};
	}
	Packet Prepare(const CopyTokens&, facade::PrepareContext& context) { return PreparePacket(m_state, context); }
	static void Record(const CopyTokens& tokens, const Packet& packet, facade::Recorder& recorder) {
		if (!tokens.source || !tokens.destination) return;
		recorder.CopyBuffer(tokens.destination, 0, tokens.source, 0, kBytes);
		packet.life->state->recorded.fetch_add(1);
	}

private:
	std::shared_ptr<State> m_state;
};

class SampleModule final : public facade::Module {
public:
	SampleModule(org::modules::IModuleHost* host, Options options) : Module(host), m_state(std::make_shared<State>()) {
		m_state->options = std::move(options);
		m_state->onUnregister = [this] { RequestRebuild(); };
		const auto& services = GetServices();
		org::modules::SettingDesc frames;
		frames.id = "sample.unregisterAfter";
		frames.type = org::modules::SettingType::Int;
		frames.defaultValue = static_cast<int64_t>(m_state->options.unregisterAfter);
		frames.minimum = 0.0;
		frames.category = "Sample";
		frames.description = "Frames before the facade sample stops adding passes (0: never)";
		services.RegisterSetting(frames);
		Keep(services.Command("sample.status", "the facade sample's packet counts",
			[state = m_state](const org::modules::CommandRequest&) { return org::modules::CommandReply::Ok("{" + state->Counts() + "}"); }));
	}
	~SampleModule() override {
		std::scoped_lock lock(m_state->mutex);
		m_state->onUnregister = nullptr;
	}

	void Describe(facade::ManifestBuilder& manifest) override {
		manifest.Name("Sample");
		if (!m_state->options.epoch.empty()) manifest.UsesEpoch(m_state->options.epoch);
	}

	// The buffers are made once, for the first graph, and shared by every graph after.
	void Setup(facade::ModuleSetup&) override {
		std::scoped_lock lock(m_state->mutex);
		if (m_state->source) return;
		m_state->source = facade::OwnedResource::CreateBuffer(
			{"Sample::Source", kBytes, 0, facade::Usage::UnorderedAccess | facade::Usage::CopySource});
		m_state->destination = facade::OwnedResource::CreateBuffer({"Sample::Destination", kBytes, 0, facade::Usage::CopyDestination});
	}

	void AddPasses(facade::PassList& passes) override {
		const auto build = m_state->builds.fetch_add(1) + 1;
		m_state->unregisterAfter = static_cast<uint32_t>(GetServices().GetInt("sample.unregisterAfter", m_state->options.unregisterAfter));
		m_state->Log("build " + std::to_string(build));
		if (m_state->unregistering) return;
		auto clear = passes.Compute<ClearPass>("Sample::Clear", m_state);
		clear.ForceQueue(facade::Queue::Graphics);
		auto copy = passes.Copy<CopyPass>("Sample::Copy", m_state);
		copy.After("Sample::Clear").ForceQueue(facade::Queue::Graphics);
		if (!m_state->options.epoch.empty()) {
			clear.Epoch(m_state->options.epoch);
			copy.Epoch(m_state->options.epoch);
		}
	}

	void Teardown() override { m_state->Log("teardown: {" + m_state->Counts() + "}"); }

	const State& GetState() const { return *m_state; }

private:
	std::shared_ptr<State> m_state;
};

// Compiled only: a pass with every optional member, so that the adapter's optional paths are instantiated.
struct EveryMemberPass {
	struct Tokens {
		facade::View optional;
		facade::ClearView clearable;
		facade::View target;
	};
	struct Frame {
		uint32_t slot = 0;
		bool operator==(const Frame&) const = default;
	};

	Tokens Declare(facade::Builder& builder) {
		Tokens tokens;
		tokens.optional = builder.Read(facade::OptionalImport("SampleIn::Optional"));
		tokens.clearable = builder.Clearable("Sample::Clearable");
		tokens.target = builder.RenderTarget(facade::ResourceRef("Sample::Target").Mips(0, 1));
		return tokens;
	}
	Frame Prepare(const Tokens&, facade::PrepareContext& context) { return {context.FrameSlot()}; }
	void Update(facade::UpdateContext& context) { (void)context.FrameSlot(); }
	void Revision(std::vector<uint64_t>& out) const { out.push_back(1); }
	bool DeclarationChanged() const { return false; }
	static void Record(const Tokens& tokens, const Frame& frame, facade::Recorder& recorder) {
		facade::Constants constants{};
		constants[0] = recorder.Index(tokens.optional);
		constants[1] = frame.slot;
		recorder.Clear(tokens.clearable, 0u);
		recorder.UavBarrier();
		const facade::ColorTarget color{tokens.target, true};
		facade::RenderingDesc rendering;
		rendering.colors = {&color, 1};
		rendering.width = 1;
		rendering.height = 1;
		facade::RenderingScope scope(recorder, rendering);
	}
};

// The recorder's commands need a recording context, so this is only compiled.
[[maybe_unused]] void RecorderShapes(facade::Recorder& recorder, const facade::Pipeline& pipeline, const facade::CommandSignature& signature,
	const facade::View& view, const facade::ResourceToken& arguments, const facade::ClearView& clear) {
	facade::Constants constants{};
	constants[0] = recorder.Index(view);
	recorder.Dispatch(pipeline, constants, 1);
	recorder.Dispatch(pipeline, constants, 4, 2, 1);
	recorder.DispatchIndirect(pipeline, constants, signature, arguments);
	recorder.DispatchIndirect(pipeline, constants, signature, arguments, 0, 4, arguments, 16);
	recorder.BindCompute(pipeline);
	recorder.PushConstants(constants);
	recorder.ExecuteIndirect(signature, arguments);
	recorder.DispatchMesh(pipeline, constants, 1, 1, 1);
	recorder.DrawFullscreen(pipeline, constants, view, 16, 16, "Sample::Fullscreen");
	recorder.Clear(clear, 1.0f);
	recorder.CopyBuffer(arguments, 0, facade::ResourceOf(view), 0, 4);
}

// The pass shapes the adapter deduces.
static_assert(facade::FacadePass<ClearPass> && facade::FacadePass<CopyPass> && facade::FacadePass<EveryMemberPass>);
static_assert(std::same_as<facade::TokensOf<ClearPass>, facade::NoTokens>);
static_assert(std::same_as<facade::PacketOf<ClearPass>, Packet>);
static_assert(std::same_as<facade::TokensOf<CopyPass>, CopyTokens>);
static_assert(std::same_as<facade::PacketOf<CopyPass>, Packet>);
static_assert(facade::RecordsPacket<ClearPass> && facade::RecordsTokensAndPacket<CopyPass>);
static_assert(!facade::HasRevision<CopyPass> && !facade::HasUpdate<CopyPass> && !facade::HasDeclarationChanged<CopyPass>);
static_assert(facade::HasRevision<EveryMemberPass> && facade::HasUpdate<EveryMemberPass> && facade::HasDeclarationChanged<EveryMemberPass>);
// Only a pass that can change its declaration is an IDynamicDeclaredResources to the graph.
static_assert(std::derived_from<facade::NativePass<EveryMemberPass>, org::IDynamicDeclaredResources>);
static_assert(!std::derived_from<facade::NativePass<CopyPass>, org::IDynamicDeclaredResources>);
static_assert(std::derived_from<facade::NativePass<CopyPass>, org::RenderPass>);

// Instantiates the adapter's members for each pass without calling them.
template<class P>
void InstantiateAdapter() {
	using Adapter = facade::NativePass<P>;
	[[maybe_unused]] auto declare = &Adapter::Declare;
	[[maybe_unused]] auto prepare = &Adapter::Prepare;
	[[maybe_unused]] auto record = &Adapter::Record;
	[[maybe_unused]] auto update = &Adapter::Update;
}

void TestPassShapes() {
	InstantiateAdapter<ClearPass>();
	InstantiateAdapter<CopyPass>();
	InstantiateAdapter<EveryMemberPass>();
	[[maybe_unused]] auto revision = &facade::NativePass<EveryMemberPass>::Revision;

	// A lambda pass: its tokens and packet come from the functions.
	auto lambda = facade::MakeLambdaPass(
		[](facade::Builder& builder) { return CopyTokens{builder.CopySource("Sample::Source"), {}}; },
		[](const CopyTokens&, facade::PrepareContext& context) { return context.FrameSlot(); },
		[](const CopyTokens&, const uint32_t&, facade::Recorder&) {});
	using Lambda = decltype(lambda);
	static_assert(std::same_as<facade::TokensOf<Lambda>, Lambda::Bound>);
	static_assert(std::same_as<facade::PacketOf<Lambda>, uint32_t>);
	static_assert(facade::RecordsTokensAndPacket<Lambda>);
	InstantiateAdapter<Lambda>();
}

void TestModule() {
	org::modules::DefaultModuleHost host;
	Options options;
	options.epoch = "visibility";
	options.unregisterAfter = 3;
	auto module = std::make_shared<SampleModule>(&host, options);
	uint32_t rebuilds = 0;
	module->SetRebuildRequest([&] { ++rebuilds; });

	// The manifest the graph validates when the extension is added.
	auto extension = facade::MakeExtension(module);
	const org::ModuleManifest* manifest = extension->GetManifest();
	assert(manifest);
	assert(manifest->module == "Sample");
	assert(manifest->epochsUsed == std::vector<std::string>{"visibility"});
	assert(manifest->imports.empty());
	org::ValidateModuleManifest(*manifest);

	// A factory makes instances over the same module.
	// (The factory holds the module too, so it goes before the module's lifetime is checked below.)
	auto factory = facade::ExtensionFactory(module);
	auto second = factory();
	assert(second && second->GetManifest() && second->GetManifest()->module == "Sample");
	factory = {};

	// Its setting and its command, through the host's services.
	assert(host.Settings().GetInt("sample.unregisterAfter", -1) == 3);
	assert(host.Commands().Contains("sample.status"));
	const auto reply = host.Dispatch("sample.status", "{}");
	assert(reply.ok);
	assert(reply.text.find("\"prepared\":0") != std::string::npos);

	// The rebuild request goes to the host's hook.
	module->RequestRebuild();
	assert(rebuilds == 1);

	// The command goes with the module.
	module->SetRebuildRequest(nullptr);
	extension.reset();
	second.reset();
	module.reset();
	assert(!host.Commands().Contains("sample.status"));
}

void TestServices() {
	org::modules::DefaultModuleHost host;
	org::modules::ShaderInterface view;
	view.id = "sample.view.v1";
	view.include = "SampleHost/view.hlsli";
	view.defines = {{"SAMPLE_VIEW", "1"}};
	host.ShaderInterfaces().RegisterInterface(view);
	const facade::Services services(&host);
	assert(services.Settings() == &host.Settings());
	assert(services.Pipelines() == nullptr);
	assert(!services.ComputePipeline(L"SampleShaders/sample.hlsl", L"main", "Sample.Main"));

	const auto found = services.Interfaces({"sample.view.v1"}, {"sample.wind.v1"});
	assert(found.Complete());
	assert(found.Find("sample.view.v1") != nullptr);
	assert(found.Find("sample.wind.v1") == nullptr);
	assert(found.Defines().size() == 1 && found.Defines()[0].name == L"SAMPLE_VIEW" && found.Defines()[0].value == L"1");
	const auto missing = services.Interfaces({"sample.lighting.v1"});
	assert(!missing.Complete() && missing.Missing().size() == 1);

	// Without a host every helper degrades.
	const facade::Services none;
	assert(!none.RegisterSetting({}));
	assert(!none.Command("sample.none", "", nullptr));
	assert(none.GetInt("sample.none", 5) == 5);
}

} // namespace sample

int main() {
	sample::TestPassShapes();
	sample::TestModule();
	sample::TestServices();
	std::puts("ORGModuleFacadeSample passed");
	return 0;
}
