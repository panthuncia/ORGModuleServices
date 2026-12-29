# Video memory budget

`include/ORGModuleServices/Memory/` (`org::services::memory`, in `ORGModuleServices`) keeps a process inside the driver's
video memory budget alongside OpenRenderGraph's allocator.

| File            | What                                                                                                  |
| --------------- | ----------------------------------------------------------------------------------------------------- |
| `BudgetTarget.h` | The one target every consumer reads: a share of the budget, with hysteresis. std only.               |
| `BlockTrim.h`   | Gives the allocator's empty blocks back to the driver while use is over the target.                    |
| `DeviceHeaps.h` | The driver's budget and use per segment group, the allocator's blocks, and live allocations by owner.  |

## The target

A process has several ways to free video memory: unload content, lower texture detail, release empty allocator blocks,
move allocations out of sparse blocks. Each reads the same `BudgetTarget`. With a target each, the one with the lowest
would do all the work, and the others would fill their room up to their own share.

- `Limit(budget)` is `Percent()` of the budget (80% by default, at most 92%). Use above it is over the target.
- `Aim(budget)` is two points lower. Once over, use stays over until it is down to `Aim`, so use that sits at the target
  does not start and stop the consumers. `Follow(usage, budget)` applies that rule; `Over()` is its last answer.
- `Highest(budget)` is the 92% share: past it, what a frame allocates next no longer fits.
- `SetReleasing` is memory one consumer is about to free, and `SetPendingFrees` memory waiting in a deferred free queue,
  which the driver still counts. The others leave both out of the excess they act on.
- A test budget (`SetTestBudget`, or the constructor's argument) lowers the driver's budget for every reader, so a run that
  uses little memory still reaches the target.

## The empty-block trim

The allocator frees a block that empties only when a second one is already empty, or when the budget is exceeded at that
moment, and keeps one empty block per pool in reserve. When the budget falls later (another application takes memory),
nothing looks at those blocks again. `BlockTrim::AtFrameEnd` reads the budget once a second, and at once after
`NotifyFocus(true)` or a test budget change. While use less the pending frees is over the target, it frees every empty
video memory block, the reserve included, and the range pool's kept pages; at 90% of the system memory budget it frees the
empty system memory blocks. An empty block holds no allocation, so nothing the GPU uses goes, and nothing moves.

Its `drainPendingFrees` hook tells the host when use is past the limit while released memory still waits in its deferred free
queue, so the queue can drain at once. `BudgetTarget::DriverBudget()` is the budget the last check read. It logs each crossing of the target and each release through spdlog;
`LogCensus` logs the allocator's blocks per segment group.

## Device heaps

`ReadDeviceHeaps(device)` returns each segment group's capacity, the driver's use and budget, whether the driver clamps the
use it reports at the budget (past it the real use cannot be read), and the allocator's block and allocation bytes.
`ReadAllocationOwners` lists the allocator's live allocations by owner label, with the bytes that asked for video memory and
were placed in system memory (`SpilledBytes` sums them).

Tests: `tests/Memory` (`ORGBudgetTargetTests`), the target's shares, test budget and hysteresis. CPU only.
