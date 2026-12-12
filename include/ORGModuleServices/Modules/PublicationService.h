#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ORGModuleServices/GrowthPolicy.h>

namespace org { class IResourceResolver; }

// The publication service: how a module's Published resources change while frames run (Module_Resource_Ownership.md, C2).
//
// A Published resource is sized by content, such as program storage, a record pool or bin-sized buffers. Its content changes
// while frames run, so it cannot be a graph resource that only a rebuild resizes. Instead:
// - The module registers a buffer family for it, and gets the family's id.
// - The module posts intents to the family: a whole new image, or writes over the previous one. Each intent asks for a new
//   version. Growth is a new version, never a resize in place.
// - The host builds versions off the frame thread and publishes them. A frame binds the version it accepted. It never sees a
//   version it did not accept, and a version stays alive while a frame in flight binds it.
// - The module provides the family's resolver (Resolver) for its export, so passes declare it like any resource.
//
// Families may be grouped. A group's families publish together: a frame binds versions of one group post (PostGroup), never a
// mix of two. Use a group for buffers that must agree, such as a program table's rows, constants and spans.
//
// The host decides when versions are built and published. It may hold publication (a budget, a loading screen) without the
// module knowing. BasicRenderer implements the service over its state graph. DefaultModulePublicationService
// (DefaultPublicationService.h) implements it over ORGModuleServices' own state graph, for small hosts and tests.
namespace org::modules {

// One published buffer a module makes.
struct BufferFamilyDesc {
	// For traces and messages: "::"-segmented, for example "Materials::RecordPool".
	std::string name;
	// Bytes per element. Required. The buffer is a structured buffer of this stride.
	uint32_t elementStride = 0;
	// The capacity a version gets for the elements it holds. A version holds at least the capacity its intent asks for.
	services::GrowthPolicy growth = services::GrowthPolicy::Doubling(64);
	// The GPU writes the buffer whole, such as a buffer a pass fills each frame. Intents upload nothing, and a new version starts
	// without contents. The buffer has an unordered access view.
	bool gpuWritten = false;
	// The GPU also changes the buffer, beside the intents' contents: a counter its passes advance, words they reduce into. The
	// buffer has an unordered access view, and each intent is a new version that starts with the intent's contents, even when
	// they equal the last intent's (what the GPU wrote since is not the image). Writes apply to the last intent's image. Not
	// with gpuWritten.
	bool gpuModified = false;
	// A hint for the host's backing pools: families with the same hint may share one. Empty: the host's choice.
	std::string pool;
};

// One change to a family: what its next version holds.
struct BufferIntent {
	// The elements the version holds.
	uint64_t elementCount = 0;
	// The capacity the version holds at least. 0: from the family's growth policy.
	uint64_t capacity = 0;
	// A whole new image: elementCount * elementStride bytes. Empty for a gpuWritten family, or with writes.
	std::vector<std::byte> image;
	// Writes over the previous version's contents, for a family that is not gpuWritten. Bytes past the previous version's
	// elements, up to elementCount, start as zero.
	struct Write {
		uint64_t byteOffset = 0;
		std::vector<std::byte> bytes;
	};
	std::vector<Write> writes;
};

class IModulePublicationService {
public:
	static constexpr std::string_view kId = "org.modules.publication";
	using FamilyId = uint32_t;
	using GroupId = uint32_t;
	static constexpr GroupId kNoGroup = 0;

	virtual ~IModulePublicationService() = default;

	// A group whose families publish together. Its id is never kNoGroup.
	virtual GroupId CreateGroup(std::string name) = 0;
	// Registers a family, in `group` or in none. Throws std::invalid_argument without a stride, or for an unknown group. Until
	// its first version is accepted, frames bind an empty buffer of the policy's minimum capacity.
	virtual FamilyId RegisterFamily(BufferFamilyDesc desc, GroupId group = kNoGroup) = 0;
	// Any thread: asks for the family's next version. Throws std::invalid_argument for a family in a group (use PostGroup), an
	// unknown family, or an intent that does not fit the family (an image of the wrong size, contents for a gpuWritten family).
	virtual void Post(FamilyId family, BufferIntent intent) = 0;
	// Any thread: the next version of each family of a group, published together. Every family of the group gets one intent.
	// Throws std::invalid_argument when an intent does not fit, or when the intents do not name each family of the group once.
	virtual void PostGroup(GroupId group, std::vector<std::pair<FamilyId, BufferIntent>> intents) = 0;
	// The resolver the module provides for the family's export (IResourceProvider::ProvideResolver). Each frame binds the
	// version it accepted.
	virtual std::shared_ptr<IResourceResolver> Resolver(FamilyId family) = 0;
};

} // namespace org::modules
