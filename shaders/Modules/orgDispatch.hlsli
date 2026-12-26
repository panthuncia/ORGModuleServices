#ifndef ORG_DISPATCH_HLSLI
#define ORG_DISPATCH_HLSLI

// D3D12 allows 65535 thread groups a dimension, and Vulkan guarantees no more. A kernel that writes indirect arguments for a
// list of any length splits the group count over X and Y with OrgDispatchGroups, and the kernel those arguments run gets its
// position in the list back from OrgDispatchLinearGroup or OrgDispatchLinearThread. Both sides must use this header.
//
// Up to 65535 groups the split is (groups, 1, 1). Above it, the last row may run past the end of the list, so the consumer
// must compare its position with the list's count.
#define ORG_DISPATCH_MAX_GROUPS 65535u

uint3 OrgDispatchGroups(uint groupCount)
{
    const uint fullRows = groupCount / ORG_DISPATCH_MAX_GROUPS;
    const uint rows = fullRows + (groupCount % ORG_DISPATCH_MAX_GROUPS != 0u ? 1u : 0u);
    return uint3(min(groupCount, ORG_DISPATCH_MAX_GROUPS), max(rows, 1u), 1u);
}

// From SV_GroupID.xy.
uint OrgDispatchLinearGroup(uint2 groupId)
{
    return groupId.x + groupId.y * ORG_DISPATCH_MAX_GROUPS;
}

// From SV_DispatchThreadID.xy, for a kernel of numthreads(threadsPerGroup, 1, 1).
uint OrgDispatchLinearThread(uint2 dispatchThreadId, uint threadsPerGroup)
{
    return dispatchThreadId.x + dispatchThreadId.y * ORG_DISPATCH_MAX_GROUPS * threadsPerGroup;
}

#endif // ORG_DISPATCH_HLSLI
