# Video memory budget

`include/ORGModuleServices/Memory/` (`org::services::memory`, in `ORGModuleServices`) keeps a process inside the driver's
video memory budget alongside OpenRenderGraph's allocator.

| File            | What                                                                                                  |
| --------------- | ----------------------------------------------------------------------------------------------------- |
| `BudgetTarget.h` | The one target every consumer reads: a share of the budget, with hysteresis. std only.               |
| `MemoryShares.h` | Who holds how much, and who gives back first when memory is short. std only.                          |
| `BlockTrim.h`   | Gives the allocator's empty blocks back to the driver while use is over the target.                    |
| `SlabDrain.h`   | Which slabs of a cache get memory, are emptied, and are given back. std only.                           |
| `SlabPool.h`    | A `SlabBuffer` run by a `SlabDrain`: what a cache holds and updates once a frame.                       |
| `SlabRanges.h`  | Ranges of any size in a `SlabPool`, for data the CPU places and frees.                                  |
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

## Who gives back first

Large holders register with `MemoryShares` and report what they hold, what of it is leaving or idle, and what they would take if there
were room. The host calls `Update` with the process's use and the driver's budget. Memory is short when use, with what is missing and
without what is leaving, goes over `Limit`, until it is down to `Aim`. Then, in this order:

1. What is empty goes by itself and counts as gone.
2. Caches let go of idle contents. There is one age for all of them, `IdleMs()`, so the longest idle goes first whoever has it. It halves
   every half second, from 60 s to 5 s at the least (some contents are needed every few seconds only), but not while a cache is still busy with the last step (for 3 s at most).
3. The flexible client, texture streaming, fits what it holds to `Allowance()`: the limit less what others hold, where idle and leaving
   memory does not count as held. So it gives up nothing while others have idle contents, and it never gets less than its minimum share.

The age doubles again after 10 s in which memory was not short, if twice the idle memory would still fit. That keeps memory from being
given back and taken again in turns.

Clients are polled, not called: they report, and read the age and the allowance, each on its own thread. A cache does not ask before it
takes memory. When memory is short, the falling age makes it use its own old contents first.

## The empty-block trim

The allocator frees a block that empties only when a second one is already empty, or when the budget is exceeded at that
moment, and keeps one empty block per pool in reserve. When the budget falls later (another application takes memory),
nothing looks at those blocks again. `BlockTrim::AtFrameEnd` reads the budget once a second, and at once after
`NotifyFocus(true)` or a test budget change. While use less the pending frees is over the target, it frees every empty
video memory block, the reserve included, and the range pool's kept pages; at 90% of the system memory budget it frees the
empty system memory blocks. An empty block holds no allocation, so nothing the GPU uses goes, and nothing moves.

Its `onBudget` hook gives the host the budget at each check, and says when the pending frees alone push use past the limit,
so the host's deferred free queue can drain at once. It logs each crossing of the target and each release through spdlog;
`LogCensus` logs the allocator's blocks per segment group.

## Device heaps

`ReadDeviceHeaps(device)` returns each segment group's capacity, the driver's use and budget, whether the driver clamps the
use it reports at the budget (past it the real use cannot be read), and the allocator's block and allocation bytes.
`ReadAllocationOwners` lists the allocator's live allocations by owner label, with the bytes that asked for video memory and
were placed in system memory (`SpilledBytes` sums them).

## Slabs of a cache

`SlabDrain` decides for a cache whose memory comes in slabs (OpenRenderGraph's `SlabBuffer`) which slabs get memory, which are
emptied and when an emptied one may be released. The owner gives it a live count per slab, which the owner or the GPU keeps, so its cost
follows the slabs and never the entries. The rules:

- A group (a size class, or the whole cache) short of its room gets closing slabs back first, then `missing` says how much to ask for.
- A group with a slab too many for `settleTicks` closes the emptiest one, unless more than `drainBelow` of it is live. When memory
  is short, that limit does not count. All slabs with nothing in them close at once, others one at a time.
- A closed slab is `empty` once counts taken after the closing have shown nothing live for `quietTicks`. The owner then releases it.

An owner that wants a slab's memory for another group calls `Vacate`: the slab closes at once and does not open again, and its contents need no place in the
group's other slabs. `SlabPool::Coming` says what a group has asked for that is not here yet.

The owner hands out nothing in a closed slab, and moves what lives there or lets it go. A cache that could hand out again what a frame
still reads sets `reopens` to false.

`SlabPool` puts the two together, and is what a cache holds: one `Update` a frame with the room each group should have, then the state of each
slab, which the cache hands on to whoever gives out places. Slabs a cache needs all the time are its own from the start (`Keep`). `Full` says
that missing room does not come (the limit, or no memory), so that the cache lets go of more. `Report` makes the log line.

A cache with large and small slabs has groups whose runs are of two lengths, in one buffer. The small ones go to its end (`Group::place.atTheEnd`) and the large ones start at multiples of their
length (`place.every`), so small slabs spoil few places for large ones. `CanGet` says for a group whether a run of its length has a place.

`SlabRanges` is for data that the CPU places and frees, in ranges of any size up to a slab. A range that finds no place has a slab asked for, and the
owner tries again in a later frame. It moves nothing: a slab goes back when its owner has freed all that is in it.

Tests: `tests/Memory`: `ORGMemorySharesTests` (pretend caches and textures under a falling budget: order, one step at a time, no swinging,
the minimum share, recovery), `ORGBudgetTargetTests` (the target's shares, test budget and hysteresis) and `ORGSlabDrainTests` (the rules, a cache
with random load and late counts, the cost with ten times the entries), CPU only, and `ORGSlabPoolTests` (memory made up in the test).
