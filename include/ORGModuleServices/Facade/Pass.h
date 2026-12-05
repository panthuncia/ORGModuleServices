#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "Interfaces/IDynamicDeclaredResources.h"
#include "Render/PassExecutionContext.h"
#include "Render/PreparedPass.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "Render/Runtime/UploadTypes.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/Resource.h"

#include <ORGModuleServices/Facade/Backend.h>
#include <ORGModuleServices/Facade/Builder.h>
#include <ORGModuleServices/Facade/Recorder.h>
#include <ORGModuleServices/Facade/Resources.h>

// A facade pass: a plain class with the native typed pass's shape (TypedRenderGraphPass.h), written against facade types.
//
//   Tokens Declare(Builder&);                              // the accesses and pipelines; their tokens. Or void.
//   Packet Prepare(const Tokens&, PrepareContext&);        // optional: this frame's values. Or Prepare(PrepareContext&).
//   static void Record(const Tokens&, const Packet&, Recorder&);   // or Record(const Packet&, Recorder&),
//                                                                  // Record(const Tokens&, Recorder&), Record(Recorder&)
//   void Update(UpdateContext&);                           // optional: per-frame work on the preparation thread (uploads)
//   void Revision(std::vector<uint64_t>&) const;           // optional: opts into kept recordings, as the native pass
//   bool DeclarationChanged() const;                       // optional: asked every frame; true declares the pass again
//
// Tokens and Packet are values the facade copies and moves. Tokens must be copyable; Packet must be movable and own what
// Record reads (no pointers into the pass). Record is static: it runs later, maybe on another thread, maybe again for a kept
// recording.
//
// On Backend A, PassList (Module.h) wraps the class in NativePass, a TypedRenderGraphPass, so the graph sees an ordinary
// typed pass: Declare's tokens are its bindings, Prepare's packet its frame data. Nothing is added per frame beyond what a
// hand-written typed pass does, except the clears ClearOnEntry asked for.
namespace org::modules::facade {

// A pass without tokens or without a packet.
struct NoTokens {};
using NoPacket = org::EmptyPassFrameData;

// The frame a pass prepares for. Valid only during Prepare.
class PrepareContext {
public:
	explicit PrepareContext(const org::PassPrepareContext& native) : m_native(native) {}
	PrepareContext(const PrepareContext&) = delete;
	PrepareContext& operator=(const PrepareContext&) = delete;

	// The graph's count of its executions, from 1.
	uint64_t ExecutionIndex() const noexcept { return m_native.executionIndex; }
	// The ring slot this execution prepares into (not a count).
	uint32_t FrameSlot() const noexcept { return m_native.frameIndex; }
	float DeltaTime() const noexcept { return m_native.deltaTime; }

	// Keeps owner alive until the packet's GPU work retires.
	template<class T>
	void Keep(std::shared_ptr<T> owner) const { m_native.Retain(std::move(owner)); }

	// Callbacks for this packet's submission, completion or abandonment, with state the packet keeps. Any thread. A pass with
	// Revision should not use them: a kept recording is submitted again without a new packet.
	template<class State>
	struct PacketEvents {
		void (*submitted)(State&, uint64_t submission) = nullptr;
		void (*completed)(State&, uint64_t submission) = nullptr;
		void (*abandoned)(State&) = nullptr;
	};
	template<class State>
	void Track(std::shared_ptr<State> state, PacketEvents<State> events) const {
		struct Tracked {
			std::shared_ptr<State> state;
			PacketEvents<State> events;
		};
		auto tracked = std::make_shared<Tracked>(Tracked{std::move(state), events});
		m_native.template Reserve<Tracked>(std::move(tracked),
			[](Tracked& t, org::SubmissionContext context) { if (t.events.submitted) t.events.submitted(*t.state, context.submissionID); },
			[](Tracked& t, org::CompletionContext context) { if (t.events.completed) t.events.completed(*t.state, context.submissionID); },
			[](Tracked& t, org::AbandonReason) { if (t.events.abandoned) t.events.abandoned(*t.state); });
	}

	// Backend A. The host's per-frame data (IHostExecutionData), as a native pass reads it.
	const org::IHostExecutionData* NativeHostData() const noexcept { return m_native.preparationData; }
	const org::PassPrepareContext& Native() const noexcept { return m_native; }

private:
	const org::PassPrepareContext& m_native;
};

namespace detail {
// How UpdateContext uploads: the pass adapter forwards to its RenderGraphPass::UploadBufferData.
class Uploader {
public:
	virtual void UploadBytes(std::shared_ptr<org::Resource> destination, size_t offset, const void* data, size_t byteCount) const = 0;

protected:
	~Uploader() = default;
};
} // namespace detail

// A frame's update, on the preparation thread, before any pass of the frame prepares. For work Prepare must not do:
// uploads and state other passes read.
class UpdateContext {
public:
	UpdateContext(const org::UpdateExecutionContext& native, const detail::Uploader& uploader) : m_native(native), m_uploader(uploader) {}
	UpdateContext(const UpdateContext&) = delete;
	UpdateContext& operator=(const UpdateContext&) = delete;

	uint32_t FrameSlot() const noexcept { return m_native.frameIndex; }
	float DeltaTime() const noexcept { return m_native.deltaTime; }

	// Writes bytes into a buffer the module owns, ahead of this frame's passes.
	void Upload(const OwnedResource& destination, size_t offset, const void* data, size_t byteCount) const {
		m_uploader.UploadBytes(destination.Native(), offset, data, byteCount);
	}

	// Backend A.
	const org::IHostExecutionData* NativeHostData() const noexcept { return m_native.hostData; }
	const org::UpdateExecutionContext& Native() const noexcept { return m_native; }
	void Upload(std::shared_ptr<org::Resource> destination, size_t offset, const void* data, size_t byteCount) const {
		m_uploader.UploadBytes(std::move(destination), offset, data, byteCount);
	}

private:
	const org::UpdateExecutionContext& m_native;
	const detail::Uploader& m_uploader;
};

namespace detail {

template<class P>
constexpr auto TokensTypeOf() {
	if constexpr (requires(P& pass, Builder& builder) { pass.Declare(builder); }) {
		using Result = std::remove_cvref_t<decltype(std::declval<P&>().Declare(std::declval<Builder&>()))>;
		if constexpr (std::is_void_v<Result>) return std::type_identity<NoTokens>{};
		else return std::type_identity<Result>{};
	} else {
		return std::type_identity<NoTokens>{};
	}
}

template<class P>
inline constexpr bool kDeclaresTokens = !std::same_as<typename decltype(TokensTypeOf<P>())::type, NoTokens>;

} // namespace detail

template<class P>
using TokensOf = typename decltype(detail::TokensTypeOf<P>())::type;

template<class P>
concept PreparesWithTokens = requires(P& pass, const TokensOf<P>& tokens, PrepareContext& context) { pass.Prepare(tokens, context); };
template<class P>
concept PreparesPlain = requires(P& pass, PrepareContext& context) { pass.Prepare(context); };

namespace detail {

template<class P>
constexpr auto PacketTypeOf() {
	if constexpr (PreparesWithTokens<P>)
		return std::type_identity<std::remove_cvref_t<decltype(std::declval<P&>().Prepare(std::declval<const TokensOf<P>&>(), std::declval<PrepareContext&>()))>>{};
	else if constexpr (PreparesPlain<P>)
		return std::type_identity<std::remove_cvref_t<decltype(std::declval<P&>().Prepare(std::declval<PrepareContext&>()))>>{};
	else
		return std::type_identity<NoPacket>{};
}

} // namespace detail

template<class P>
using PacketOf = typename decltype(detail::PacketTypeOf<P>())::type;

template<class P>
concept HasRevision = requires(const P& pass, std::vector<uint64_t>& out) { pass.Revision(out); };
template<class P>
concept HasUpdate = requires(P& pass, UpdateContext& context) { pass.Update(context); };
template<class P>
concept HasDeclarationChanged = requires(const P& pass) { { pass.DeclarationChanged() } -> std::convertible_to<bool>; };

template<class P>
concept RecordsTokensAndPacket = requires(const TokensOf<P>& tokens, const PacketOf<P>& packet, Recorder& recorder) {
	P::Record(tokens, packet, recorder);
};
template<class P>
concept RecordsPacket = requires(const PacketOf<P>& packet, Recorder& recorder) { P::Record(packet, recorder); };
template<class P>
concept RecordsTokens = requires(const TokensOf<P>& tokens, Recorder& recorder) { P::Record(tokens, recorder); };
template<class P>
concept RecordsNothing = requires(Recorder& recorder) { P::Record(recorder); };

// Whether P is a facade pass: it has one of the static Record forms.
template<class P>
concept FacadePass = RecordsTokensAndPacket<P> || RecordsPacket<P> || RecordsTokens<P> || RecordsNothing<P>;

namespace detail {

// What the native pass keeps as its bindings: the pass's tokens and the clears its declaration asked for.
template<class Tokens>
struct NativeBindings {
	Tokens tokens;
	std::vector<EntryClear> clears;
};

// The native pass implements IDynamicDeclaredResources only for a pass with DeclarationChanged: the graph treats passes
// with that interface differently, so a pass without it must not have it.
template<class Derived>
struct DynamicDeclarations : org::IDynamicDeclaredResources {
	bool DeclaredResourcesChanged() const override { return static_cast<const Derived&>(*this).Object().DeclarationChanged(); }
};
struct NoDynamicDeclarations {};

template<class P, class Derived>
using DynamicDeclarationsOf = std::conditional_t<HasDeclarationChanged<P>, DynamicDeclarations<Derived>, NoDynamicDeclarations>;

} // namespace detail

// Backend A: a facade pass as a native typed pass.
template<FacadePass P>
class NativePass final
	: public org::TypedRenderGraphPass<NativePass<P>, PacketOf<P>, detail::NativeBindings<TokensOf<P>>>
	, public detail::DynamicDeclarationsOf<P, NativePass<P>>
	, private detail::Uploader {
public:
	using Tokens = TokensOf<P>;
	using Packet = PacketOf<P>;
	using Bindings = detail::NativeBindings<Tokens>;
	static_assert(std::copy_constructible<Tokens>, "A facade pass's tokens must be copyable values");
	static_assert(org::OwnedPassFrameData<Packet>, "A facade pass's packet must be a movable value, not a pointer or reference");

	template<class... Args>
	explicit NativePass(org::RenderGraph* graph, Args&&... args) : m_graph(graph), m_pass(std::forward<Args>(args)...) {}

	P& Object() noexcept { return m_pass; }
	const P& Object() const noexcept { return m_pass; }

	Bindings Declare(org::PassBuilder& native) {
		Builder builder(native, m_graph);
		if constexpr (detail::kDeclaresTokens<P>) {
			Tokens tokens = m_pass.Declare(builder);
			return Bindings{std::move(tokens), builder.TakeEntryClears()};
		} else {
			if constexpr (requires(P& pass, Builder& declaration) { pass.Declare(declaration); }) m_pass.Declare(builder);
			return Bindings{Tokens{}, builder.TakeEntryClears()};
		}
	}

	Packet Prepare(const Bindings& bindings, const org::PassPrepareContext& native) {
		PrepareContext context(native);
		if constexpr (PreparesWithTokens<P>) return m_pass.Prepare(bindings.tokens, context);
		else if constexpr (PreparesPlain<P>) return m_pass.Prepare(context);
		else return Packet{};
	}

	static void Record(const Bindings& bindings, const Packet& packet, org::PassRecordContext& native) {
		Recorder recorder(native);
		for (const auto& clear : bindings.clears) recorder.RecordEntryClear(clear);
		if constexpr (RecordsTokensAndPacket<P>) P::Record(bindings.tokens, packet, recorder);
		else if constexpr (RecordsPacket<P>) P::Record(packet, recorder);
		else if constexpr (RecordsTokens<P>) P::Record(bindings.tokens, recorder);
		else P::Record(recorder);
	}

	void Revision(std::vector<uint64_t>& out) const requires HasRevision<P> { m_pass.Revision(out); }

	void Update(const org::UpdateExecutionContext& native) override {
		if constexpr (HasUpdate<P>) {
			UpdateContext context(native, static_cast<const detail::Uploader&>(*this));
			m_pass.Update(context);
		} else {
			(void)native;
		}
	}

private:
	void UploadBytes(std::shared_ptr<org::Resource> destination, size_t offset, const void* data, size_t byteCount) const override {
		this->UploadBufferData(data, byteCount, org::runtime::UploadTarget::FromShared(std::move(destination)), offset);
	}

	org::RenderGraph* m_graph = nullptr;
	P m_pass;
};

// A pass made of three functions: a declaration, a preparation, and a record function that captures nothing (Record is
// static, so a capture would be state Record reads behind the graph's back). PassList::Lambda makes one.
template<class Tokens, class Packet>
class LambdaPass {
public:
	using DeclareFn = std::function<Tokens(Builder&)>;
	using PrepareFn = std::function<Packet(const Tokens&, PrepareContext&)>;
	using RecordFn = void (*)(const Tokens&, const Packet&, Recorder&);

	// The record function travels with the tokens, so the static Record can call it.
	struct Bound {
		Tokens tokens;
		RecordFn record = nullptr;
	};

	LambdaPass(DeclareFn declare, PrepareFn prepare, RecordFn record)
		: m_declare(std::move(declare)), m_prepare(std::move(prepare)), m_record(record) {}

	Bound Declare(Builder& builder) { return Bound{m_declare(builder), m_record}; }
	Packet Prepare(const Bound& bound, PrepareContext& context) { return m_prepare ? m_prepare(bound.tokens, context) : Packet{}; }
	static void Record(const Bound& bound, const Packet& packet, Recorder& recorder) {
		if (bound.record) bound.record(bound.tokens, packet, recorder);
	}

private:
	DeclareFn m_declare;
	PrepareFn m_prepare;
	RecordFn m_record = nullptr;
};

// Deduces a LambdaPass's tokens and packet from the functions.
template<class DeclareFn, class PrepareFn, class RecordFn>
auto MakeLambdaPass(DeclareFn declare, PrepareFn prepare, RecordFn record) {
	using Tokens = std::remove_cvref_t<std::invoke_result_t<DeclareFn&, Builder&>>;
	using Packet = std::remove_cvref_t<std::invoke_result_t<PrepareFn&, const Tokens&, PrepareContext&>>;
	using Pass = LambdaPass<Tokens, Packet>;
	static_assert(std::is_convertible_v<RecordFn, typename Pass::RecordFn>,
		"The record function must capture nothing: void(const Tokens&, const Packet&, Recorder&)");
	return Pass(std::move(declare), std::move(prepare), static_cast<typename Pass::RecordFn>(record));
}

} // namespace org::modules::facade
