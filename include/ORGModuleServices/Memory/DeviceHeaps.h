#pragma once

#include <rhi.h>

#include <cstdint>
#include <string>
#include <vector>

namespace org::services::memory {

/**
 * @brief The device's memory as the driver reports it (BasicRHI's QueryVideoMemoryInfo, VK_EXT_memory_budget on Vulkan), beside
 * OpenRenderGraph's allocator's blocks and its live allocations by owner label.
 */

/** @brief One segment group of the device: video memory, or system memory. */
struct HeapSegment {
    bool valid = false;
    std::uint64_t capacity = 0;         // the size of the group's heaps
    std::uint64_t usage = 0;            // the process's use, as the driver reports it
    std::uint64_t budget = 0;           // the driver's budget for this process
    bool usageAtBudget = false;         // the driver reports the use as the budget at most: past it the real use cannot be read
    std::uint64_t allocatorBlocks = 0;  // the allocator: the memory in its blocks
    std::uint64_t allocatorUsed = 0;    // of that, what its allocations use
};

/** @brief The device's video memory (local) and system memory (system). */
struct DeviceHeaps {
    HeapSegment local;
    HeapSegment system;
};

/** @brief a_device's two segment groups, with the allocator's blocks. Any thread, while the graph's device memory is live. */
DeviceHeaps ReadDeviceHeaps(rhi::Device a_device);

/** @brief One owner label's live allocations in the allocator. */
struct AllocationOwner {
    std::string label;  // empty for allocations nobody labelled
    std::uint32_t count = 0;
    std::uint64_t videoBytes = 0;
    std::uint64_t systemBytes = 0;
    std::uint64_t spilledBytes = 0;  // of systemBytes, what asked for video memory and was placed in system memory
};

/** @brief Every owner label with live allocations. Any thread, while the graph's device memory is live. */
std::vector<AllocationOwner> ReadAllocationOwners();

/** @brief The bytes of every allocation that asked for video memory and was placed in system memory. As ReadAllocationOwners. */
std::uint64_t SpilledBytes();

}  // namespace org::services::memory
