# FlickerScope

`include/ORGModuleServices/FlickerScope/` (`org::services::flicker_scope`, target `ORGModuleServices::FlickerScope`) is the
CPU half of a flicker detector. Flicker here is a frame, or up to `Layout::maxHold` frames, whose cells differ from the
frames on both sides while those two agree once camera motion is taken out: an object that vanishes for a frame, a
texture that shows its fallback for two, a light that blinks. std only; `ORG_MODULE_SERVICES_FLICKER_SCOPE=OFF` leaves it
out.

The host owns the GPU half. Its passes keep a ring of recent frames at an analysis resolution, test each held window
against its two baselines per cell of `Layout::cellPx` pixels, and append the cells over their noise threshold to a list it
reads back, in the layout `Core.h` names (`HeaderWord`, `ItemWord`): a header of frame statistics (luma histogram, a 9x8
luma grid for a dHash, counts) and one item per flagged cell. A readback of frame T carries T's own statistics and the
cells tested for the window that starts at `T - (maxHold + 1)`.

```
readback words ──Decode──> FrameStats + Cells
  ──Gates::Feed──> events: local (a component of flagged cells), widespread, flash, blank
  ──Output──> events.jsonl, fingerprint.bin, features.bin, crops/, summary.json
```

| File       | What                                                                                                   |
| ---------- | ------------------------------------------------------------------------------------------------------ |
| `Core.h`   | The readback layout, `Decode`, `Gates`, event keys (`EventId`), JSON lines, the feature dump records.  |
| `Output.h` | One worker thread per instance: decodes readbacks, runs the gates, matches crops, writes the folder.   |

## The gates

`Gates` turns each frame's flagged cells into events. Weak components need `Tuning::minArea` cells; a strong one may be a
single cell. Cells that fired within `isolationFrames` are periodic (water, foliage) and not reported. Frame-level events
come from the header: a blank frame (near black, or nearly one luma), a flash (an A-B-A on mean luma) and a widespread
frame (a large share of the valid cells flagged). A local event is held back until no frame-level event can still cover
one of its frames, since an outlier baseline makes every textured cell next to it score: every local event comes out
`maxHold + 2` frames late, in its test's order. `Flush` releases what is held at the end of a run.

## The output

`Output` takes readbacks, crops and injected-event lines from any thread and does its work on its own thread. The host
supplies three hooks in `Options`: `writeImage` (writes a crop strip, PNG by name; without it events have no crop),
`workerScope` (what the worker thread needs while it runs, such as a COM apartment for an image encoder) and `onEvent`
(each event once written, for the host's log). `Finish` drains the queue, flushes the held events and writes
`summary.json` with the gates' counters.

With `Options::dumpFeatures`, `features.bin` keeps every readback with its frame's identity. The test program replays one
through the gates with other settings:

```sh
ORGFlickerScopeGatesTests --replay <instance folder>/features.bin minArea=3 strongRatio=3
```

Tests: `tests/FlickerScope` (`ORGFlickerScopeGatesTests`), the gates on synthetic readbacks.
