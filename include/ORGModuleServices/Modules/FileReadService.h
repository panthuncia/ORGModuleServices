#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rhi.h>

// Reads from a module's own cache files (CLod's geometry pages): batched asynchronous reads straight into GPU buffers, and
// blocking reads into memory. BasicRenderer implements both over DirectStorage (its GPU and system-memory queues). A host
// without such paths offers no service, and the module reads through its own CPU code instead.
namespace org::modules {

	// One read: sizeBytes bytes at fileOffset in the file, written to destination at destinationOffset.
	struct FileReadRegion {
		uint64_t fileOffset = 0;
		uint32_t sizeBytes = 0;
		rhi::Resource destination{};
		uint64_t destinationOffset = 0;
	};

	// One read into memory: sizeBytes bytes at fileOffset in the file, replacing the contents of *destination.
	struct FileMemoryReadRegion {
		uint64_t fileOffset = 0;
		uint32_t sizeBytes = 0;
		std::vector<std::byte>* destination = nullptr;
	};

	// The reads from one file. A batch accepts or rejects each entry as a whole.
	struct FileReadBatchEntry {
		std::wstring_view path;
		std::span<const FileReadRegion> regions;
	};

	// A value on a timeline: the reads wait for it before their GPU work, and signal the completion point when done.
	struct FileReadFencePoint {
		rhi::Timeline timeline{};
		uint64_t value = 0;
	};

	enum class FileReadState : uint8_t {
		Invalid = 0,
		Pending,
		Ready,
		Failed,
	};

	struct FileReadStatus {
		FileReadState state = FileReadState::Invalid;
		std::string message;
	};

	// A submitted batch, shared by every entry it accepted. Opaque: only the service that made it can poll or wait on it.
	class FileReadTicket {
	public:
		FileReadTicket() = default;
		explicit FileReadTicket(std::shared_ptr<const void> state) : m_state(std::move(state)) {}
		bool IsValid() const noexcept { return m_state != nullptr; }
		const std::shared_ptr<const void>& State() const noexcept { return m_state; }

	private:
		std::shared_ptr<const void> m_state;
	};

	class IFileReadService {
	public:
		static constexpr std::string_view kId = "org.modules.file-read";
		static constexpr uint32_t kVersion = 1;

		virtual ~IFileReadService() = default;

		// Whether reads into GPU buffers can be submitted now.
		virtual bool CanReadToGpu() const = 0;
		// Opens the file ahead of a submission, so the submission only finds it. Any thread.
		virtual bool PrimeFile(const std::wstring& path) = 0;
		// Submits every entry as one batch with one completion: the reads wait for after before their GPU work, then signal
		// completion. outAccepted gets one flag per entry; a rejected entry does not affect the others. The ticket is invalid
		// when nothing was submitted, and outMessage then says why.
		virtual FileReadTicket SubmitGpuReads(std::span<const FileReadBatchEntry> entries, FileReadFencePoint after,
			FileReadFencePoint completion, std::vector<bool>& outAccepted, std::string* outMessage = nullptr) = 0;
		// Does not block.
		virtual FileReadStatus Poll(const FileReadTicket& ticket) const = 0;
		// Blocks until every ticket finished. False when one failed or was invalid; outMessage then says why.
		virtual bool Wait(std::span<const FileReadTicket> tickets, std::string* outMessage = nullptr) const = 0;

		// Whether reads into memory can be made now.
		virtual bool CanReadToMemory() const = 0;
		// Reads each region into its destination, one after another in the given order, and returns when they are done. Any
		// thread; it blocks the caller, so call it from an I/O task. Stops at the first failed region and returns false;
		// outMessage then says why (it may be empty). A region of zero bytes leaves its destination empty.
		virtual bool ReadToMemory(std::wstring_view path, std::span<const FileMemoryReadRegion> regions, std::string* outMessage = nullptr) = 0;
	};

} // namespace org::modules
