#include <ORGModuleServices/Memory/DeviceHeaps.h>

#include <OpenRenderGraph/DeviceMemory.h>

namespace org::services::memory {

namespace {

HeapSegment ReadSegment(rhi::Device a_device, rhi::MemorySegmentGroup a_group, const rhi::ma::Budget& a_allocator, bool a_hasAllocator) {
    HeapSegment segment;
    rhi::VideoMemoryInfo info{};
    if (a_device.QueryVideoMemoryInfo(0, a_group, info) != rhi::Result::Ok) {
        return segment;
    }
    segment.valid = true;
    segment.capacity = org::memory::MemoryCapacity(a_group);
    segment.usage = info.currentUsageBytes;
    segment.budget = info.budgetBytes;
    segment.usageAtBudget = info.usageAtBudget;
    if (a_hasAllocator) {
        segment.allocatorBlocks = a_allocator.stats.blockBytes;
        segment.allocatorUsed = a_allocator.stats.allocationBytes;
    }
    return segment;
}

}  // namespace

DeviceHeaps ReadDeviceHeaps(rhi::Device a_device) {
    DeviceHeaps heaps;
    rhi::ma::Budget local{}, system{};
    const bool hasAllocator = org::memory::AllocatorBudget(local, system);
    heaps.local = ReadSegment(a_device, rhi::MemorySegmentGroup::Local, local, hasAllocator);
    heaps.system = ReadSegment(a_device, rhi::MemorySegmentGroup::NonLocal, system, hasAllocator);
    return heaps;
}

std::vector<AllocationOwner> ReadAllocationOwners() {
    std::vector<AllocationOwner> owners;
    const auto rows = org::memory::OwnerReport();
    owners.reserve(rows.size());
    for (const auto& row : rows) {
        AllocationOwner owner;
        owner.label = row.owner ? row.owner : "";
        owner.count = row.allocationCount;
        owner.videoBytes = row.bytesBySegment[static_cast<std::size_t>(rhi::MemorySegmentGroup::Local)];
        owner.systemBytes = row.bytesBySegment[static_cast<std::size_t>(rhi::MemorySegmentGroup::NonLocal)];
        owner.spilledBytes = row.spilledBytes;
        owners.push_back(std::move(owner));
    }
    return owners;
}

std::uint64_t SpilledBytes() {
    std::uint64_t spilled = 0;
    for (const auto& owner : ReadAllocationOwners()) {
        spilled += owner.spilledBytes;
    }
    return spilled;
}

}  // namespace org::services::memory
