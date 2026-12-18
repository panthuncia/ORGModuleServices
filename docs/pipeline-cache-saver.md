# Pipeline cache saves

BasicRHI keeps an on-disk pipeline cache per device (`DeviceCreateInfo::pipelineCachePath`): it loads the file at
device creation, rejects one made on another device or driver, and writes it on `SavePipelineCache` or when the device is
destroyed. A process that ends without destroying its device keeps nothing new. `PipelineCacheSaver`
(`include/ORGModuleServices/PipelineCacheSaver.h`, `org::services`, in `ORGModuleServices`) saves while the process runs.

The host calls `Tick(device)` once a frame. `PipelineCacheSaveTimer` decides when a save is due, from the cache's change
count (pipelines the cache missed plus the pipeline binary store's entries added or first used):

- once pipelines stop coming for 5 s, since they come in bursts after a load;
- every 30 s during a burst that does not stop, so a process ended during a cold startup keeps what it built;
- at the next tick after `RequestSave`, for instance after a precompile step, without the quiet wait.

The save, the driver's serialization and the file write, runs through the host's `Post` function on a thread that may
block. One save runs at a time; a request during a save is served at the tick after. The file is replaced whole, so an
ended process leaves the last save. `SavePending` tells a host waiting for a precompile to settle whether a save is still
coming, and `WaitForSave` holds device destruction until a save in progress ends (two seconds at most).

The saver logs the cache's state at its first tick (loaded, stale, damaged or over its size cap) and each save's outcome
and the driver's creation times through spdlog.

Tests: `tests/Services` (`ORGPipelineCacheSaveTimerTests`), the timer on a hand-moved clock. CPU only.
