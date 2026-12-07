#pragma once

#include <memory>
#include <typeindex>
#include <utility>
#include <vector>

#include "Render/PassExecutionContext.h"

// A module's per-frame host data (its Frame struct: camera, sizes, switches, views), carried in the frame's
// org::IHostExecutionData. The host makes each module's frame once, when it makes the frame's host data, and the module's
// passes read it in Update, Prepare and Execute with ReadHostFrame. The frame lives exactly as long as the host data, which
// ORG keeps for as long as any pass of the frame uses it: no cache, lock or lifetime tracking on either side.
//
// A host's IHostExecutionData answers Get<std::shared_ptr<const T>>() with the module's frame. HostFrames does that for any
// number of modules: make one per frame, Put each module's frame into it, and forward TryGet to it.
namespace org::modules {

// The frame of type T that hostData carries; null when there is no host data or it carries no such frame.
template<class T>
std::shared_ptr<const T> ReadHostFrame(const IHostExecutionData* hostData) noexcept {
	if (!hostData) return nullptr;
	const auto* frame = hostData->Get<std::shared_ptr<const T>>();
	return frame ? *frame : nullptr;
}

// One frame's module frames, by type. Filled once, when the host makes the frame's host data, then read only, so it is safe
// to read from any thread.
class HostFrames {
public:
	// Adds (or replaces) the frame of type T.
	template<class T>
	void Put(std::shared_ptr<const T> frame) {
		const std::type_index type(typeid(std::shared_ptr<const T>));
		auto box = std::make_shared<const std::shared_ptr<const T>>(std::move(frame));
		for (auto& entry : m_frames) {
			if (entry.first == type) {
				entry.second = std::move(box);
				return;
			}
		}
		m_frames.emplace_back(type, std::move(box));
	}

	// The frame of type T; null when none was put.
	template<class T>
	std::shared_ptr<const T> Get() const {
		const auto* frame = static_cast<const std::shared_ptr<const T>*>(TryGet(std::type_index(typeid(std::shared_ptr<const T>))));
		return frame ? *frame : nullptr;
	}

	// For the host's IHostExecutionData::TryGet: the frame for a std::shared_ptr<const T> type, or null.
	const void* TryGet(std::type_index type) const noexcept {
		for (const auto& [key, box] : m_frames) {
			if (key == type) return box.get();
		}
		return nullptr;
	}

private:
	std::vector<std::pair<std::type_index, std::shared_ptr<const void>>> m_frames;
};

} // namespace org::modules
