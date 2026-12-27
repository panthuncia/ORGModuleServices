# The build pump

`include/ORGModuleServices/Async/BuildPump.h` (`org::async::BuildPump`, in `ORGModuleServices::AsyncScheduler`) runs shader
compiles and pipeline builds on a host scheduler's workers without taking the workers the host's other jobs need. It does
not depend on a particular scheduler: the host gives it a dispatch function and the widths.

Tasks are of four kinds, run in this order whichever runner takes them:

1. `Stage`: a shader stage, mostly a disk cache hit of a few milliseconds, else a compile.
2. `Pipeline`: a pipeline build from ready stages, which can take a hundred milliseconds or more.
3. `Reload`: a stage or pipeline that a shader reload builds again. Its old one is still in use.
4. `Background`: a build nothing waits for yet, such as a startup step that builds every pipeline a cache may want.

A stage behind a queue of builds would hold its pipeline, and what draws with it, for seconds; builds something waits for
must not queue behind a cold startup's thousand background builds. A reload of every pipeline can queue thousands of compiles
of seconds each, so a pipeline that is missing goes ahead of them.

## Runners

There are two runner pools. Foreground runners take every kind but `Background`; background runners take every kind. `Host::width(pool)` caps each pool and is read again at each dispatch: a host typically gives the
foreground half its preparation workers, and widens the background pool while nothing else needs the workers (no frame
renders, or foreground builds are queued) and narrows it otherwise. A runner past a narrowed width gives its slot back when
its task ends.

The pump is lock-free on the submit path: tasks go into one inbox queue per kind, and a submit takes a runner slot with a
compare-and-swap. A runner keeps its slot while tasks are queued, re-dispatching itself behind whatever its pool queued
meanwhile. It gives the slot back only once the queue reads empty, then looks once more, so a submit that found every slot
taken is never left without a runner.

A task that throws is ignored: tasks report failures through their own results. `Submitter(kind)` adapts the pump to
services that take a submit function.

## Background builds

`BackgroundSubmitter(pump, handle)` queues its task as a background build. `BackgroundBuild::Promote` queues it again as a
pipeline build, for when something asks for it; whichever queue reaches it first runs it, and the other finds it taken. A
promotion before the submit makes the submit queue a pipeline build.

## Progress and stats

`Progress()` counts the current batch of foreground builds (every kind but `Background`): a batch starts when one is
queued with none in flight and ends when the last finishes. `BusyNanoseconds()` sums the time all tasks ran. With
`Host::recordStats` on, `TakeStats()` reports each kind's queue waits and run times (median, 95th percentile, max, total),
the deepest queue and the most tasks running at once since the last take.

Tests: `tests/Async` (`ORGBuildPumpTests`), on a hand-run dispatcher and on threads. CPU only.
