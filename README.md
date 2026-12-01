# SOLARIS DAQ

Data acquisition system for the SOLARIS (SOLenoid And Resonance Ionization Spectroscopy) detector at FRIB, using CAEN x2730 series digitizers (VX2740, VX2745, VX2730) with DPP-PHA and DPP-PSD firmware.

## Contents

- [Architecture](#architecture)
  - [Core Classes](#core-classes)
  - [UI Classes (Qt6)](#ui-classes-qt6)
  - [Auxiliary Tools (Aux/)](#auxiliary-tools-aux)
  - [Other](#other)
  - [Dummy digitizers](#dummy-digitizers)
- [Data Formats](#data-formats)
  - [Raw Mode](#raw-mode)
- [Online Event Building](#online-event-building)
  - [Data flow](#data-flow)
  - [The build horizon](#the-build-horizon)
  - [Algorithm](#algorithm)
  - [Reading one hit: `PullNext()`](#reading-one-hit-pullnext)
  - [Parameters](#parameters)
  - [Counters](#counters)
  - [Assumptions and limits](#assumptions-and-limits)
  - [Testing](#testing)
- [Online Analyzer](#online-analyzer)
  - [Control model](#control-model)
  - [Threads](#threads)
  - [Never fill a histogram from a worker thread](#never-fill-a-histogram-from-a-worker-thread)
  - [Writing an analysis](#writing-an-analysis)
  - [Reading the status line](#reading-the-status-line)
- [Build](#build)
  - [Prerequisites](#prerequisites)
  - [Compile the DAQ](#compile-the-daq)
  - [Ubuntu 24.04 and 26.04](#ubuntu-2404-and-2604)
  - [Compile auxiliary tools](#compile-auxiliary-tools)
  - [Using CAENDig2.h](#using-caendig2h)
- [Supported Firmware](#supported-firmware)
- [Additional Features](#additional-features)
  - [Analysis Working Directory](#analysis-working-directory)
  - [End Run Script](#end-run-script)
  - [Elog Template](#elog-template)
- [Known Issues](#known-issues)
- [Design documents](#design-documents)
- [Wiki](#wiki)

## Architecture

The core digitizer control classes are independent from the Qt UI classes.

### Core Classes

| File | Description |
|------|-------------|
| ClassDigitizer2Gen.h/cpp | Digitizer control: connection, configuration, data readout, file I/O |
| Hit.h | Event data structure for decoded hits |
| LeanHit.h | 16-byte timestamped hit used by the online event builder |
| OnlineEventBuilder.h/cpp | Online event builder: merges the per-board hit rings into time-correlated events |
| EventRing.h | Buffer of built events between the builder and the analysis |
| Analysis.h | Online analysis interface (Qt-free) and the self-registration registry |
| RawDecoder.h | Decoder for raw endpoint binary blob into individual hits |
| DigiParameters.h | Register definitions for DPP-PHA and DPP-PSD firmware |
| RingBuffer.h | Lock-free single-producer / multi-consumer circular buffer |

### UI Classes (Qt6)

| File | Description |
|------|-------------|
| main.cpp | Application entry point |
| mainwindow.h/cpp | Main window: digitizer management, run control, scaler display |
| digiSettingsPanel.h/cpp | Register editing panel for board and channel settings |
| scope.h/cpp | Oscilloscope for waveform display |
| SingleHistograms.h/cpp | Per-channel energy spectra (1D histograms) |
| Analyzer.h/cpp | Online analyzer window: owns the event builder, event ring and worker threads |
| analyzers/*.cpp | The analyses themselves; each registers itself, see Online Analyzer below |
| SOLARISpanel.h/cpp | SOLARIS-specific detector mapping and configuration |
| CustomThreads.h | ReadDataThread and TimingThread for async acquisition |
| CustomWidgets.h | Custom Qt widgets (RComboBox, etc.) |
| Histogram1D.h / Histogram2D.h | Histogram classes using QCustomPlot |
| qcustomplot.h/cpp | QCustomPlot plotting library |
| macro.h | Global constants and macros |

### Auxiliary Tools (Aux/)

| File | Description |
|------|-------------|
| EventBuilder.cpp | Offline event builder: merges .sol files, builds time-correlated events, outputs ROOT trees |
| testOnlineBuilder.cpp | Verifies OnlineEventBuilder without hardware: self-test, synthetic data, .sol replay |
| SolReader.h | Reader for .sol binary data files |
| test.cpp | Comprehensive register and raw data decode tests |
| debug_raw.cpp | Dumps raw blob word contents and decoded hits for debugging |
| check_gate.cpp | Tests GateOffsetT read/write on the digitizer |

### Other

| File | Description |
|------|-------------|
| ClassInfluxDB.h/cpp | InfluxDB client for scaler rate logging |
| ClassElog.h/cpp | Wrapper around the `elog` command line client |
| ClassElogTemplate.h/cpp | Renders the elog entry from the user editable `elog.template` |

### Dummy digitizers

When a board cannot be opened, `OpenDigitizers()` creates a **dummy** `Digitizer2Gen` in its place.
A dummy exists for one reason: **to hold a settings set and read/write it to a settings file
without hardware.** The settings panel is the means of editing it, not the reason it exists.

The whole mechanism is one line in `Digitizer2Gen::WriteValue`:

```cpp
if( WriteValue(para.GetFullPara(ch_index, nChannels).c_str(), value) || isDummy){
  // ... update the in-memory settings cache (boardSettings / chSettings)
```

With no board the hardware write fails, and `|| isDummy` lets the in-memory cache accept the value
anyway, so `LoadSettingsFromFile` / `SaveSettingsToFile` round-trip normally. The same write path
skips the readback check for a dummy, `CanWriteNow()` never run-locks one, and `ReadData()`
returns at once for one; beyond that, `isDummy` is only initialised and set by `SetDummy()`.

**A dummy is a settings object, never a data source.** `readDataThread[i]` is `NULL` for one, and
it never produces a hit. Any code that reads data or talks to hardware must therefore guard on
`IsDummy()` — as `scope.cpp`, `SOLARISpanel.cpp`, `digiSettingsPanel.cpp` and `mainwindow.cpp`'s
scaler and elog paths already do.

How much that matters depends on the consumer, and the gap is worth knowing. `SingleHistograms` has no
`IsDummy()` check at all and gets away with it: a dummy's ring never advances, so its histogram
simply stays empty. The event builder cannot be so relaxed, because its build horizon is a
**minimum over boards** — a board that never delivers pins the horizon at zero and *no events are
built at all* until the stall timeout, after every reset. The same omission is cosmetic in one
place and a whole-system failure in the other, so new data consumers should assume the strict rule.

## Data Formats

The digitizer supports multiple readout formats, selected via `SetDataFormat()`:

| Format | ID | Description |
|--------|----|-------------|
| ALL | 0x00 | All metadata + 2 analog probes + 4 digital probes |
| OneTrace | 0x01 | 1 analog probe + energy/timestamp/flags |
| NoTrace | 0x02 | Energy/timestamp/flags, no waveforms |
| Minimum | 0x03 | Channel/energy/timestamp only |
| MiniWithFineTime | 0x04 | Channel/energy/timestamp/fine_timestamp |
| Raw | 0x0A | Raw binary blob from digitizer, decoded in software via RawDecoder |

### Raw Mode

Raw mode reads from the `/endpoint/raw` endpoint, which returns many events per TCP transaction (vs. one event per call for decoded endpoints). The `RawDecoder` class unpacks the big-endian 64-bit word stream into individual hits, supporting:

- Normal 2-word events (channel, timestamp, energy, energy_short, fine_timestamp, flags)
- Single-word events (EnDataReduction mode)
- Waveform events (analog/digital probe data)
- Time/counter statistics events (for scaler display without extra TCP overhead)
- Start/Stop Run special events

**Status:** The raw decoding has been tested and verified against the decoded endpoint on VX2730 DPP-PSD (firmware 2025052203), and again on VX2745 DPP-PHA (SN 32575) with `Aux/testRawDecoder` driving the board's internal test pulse. Channel, energy, timestamp and fine_timestamp all match the decoded endpoint; aggregate framing, prefix truncation, stat-event accounting, the waveform branch and the `.raw` file round-trip are verified too.

Raw is selectable from the GUI data format dropdown, and writes **`*.raw`** instead of `*.sol` — the extension is picked automatically by `OpenOutFile()` from the data format. Decode offline with `Aux/EventBuilderRaw`. Two things to know:

- `EnStatEvents` must be on, and `StartACQ()` turns it on for every format (so do the scope's start, the scalar panel's opening and "Set Default"). Under Raw `ReadStat()` returns early, so the rate display is fed entirely by the decoder's time-counter events; in the other formats it comes from the stats endpoint. Without it the trigger/saved counts read zero.
- The scope cannot run on Raw — the waveform stays inside the undecoded blob and never reaches `traceRingBuffer`. `StartScope()` forces `DataFormat::ALL` while it runs, and `StartACQ()` re-reads the combo afterwards, so the selection comes back on its own.

The pipeline is **not yet optimized**: `ReadData()` yields one decoded hit per call (to preserve the existing `ReadDataThread` loop contract), which limits throughput to roughly the same as the decoded endpoint. Higher throughput needs the pipeline restructured to save whole blobs in batch.

## Online Event Building

`OnlineEventBuilder` groups hits from all digitizers into time-correlated events while the run is
in progress. It is plain C++ — no Qt, no CAEN_FELib, no ROOT — so the same class can be driven from
the GUI, from a console tool replaying a file, or from a separate analyzer process.

### Data flow

```mermaid
flowchart LR
  subgraph D0["Digitizer 0"]
    T0["ReadDataThread"] --> R0["hitRing"]
  end
  subgraph D1["Digitizer 1"]
    T1["ReadDataThread"] --> R1["hitRing"]
  end
  subgraph DN["Digitizer N"]
    TN["ReadDataThread"] --> RN["hitRing"]
  end
  R0 --> OEB
  R1 --> OEB
  RN --> OEB
  OEB["OnlineEventBuilder<br/>(single consumer thread)"] --> EV["onEvent(BuiltHit vector)"]
```

Each digitizer owns **one** `RingBuffer<LeanHit, 262144>` — 4 MiB, roughly 262 ms of a 1 MHz board.
It is written only by that board's `ReadDataThread`, preserving the single-producer contract in
`RingBuffer.h`, and read only by the builder.

One ring per **board**, not per channel, because a board already emits all of its channels
interleaved in timestamp order (see `format_RAW.md`, Aggregate Header). Splitting per channel would
buy nothing and turn a 4-way merge into a 256-way one. `ringBuffer[]` (per-channel energies, for
`SingleHistograms`) and `traceRingBuffer` (for the scope) are unchanged and still filled alongside.

### The build horizon

The core problem: when is it safe to close an event? If you emit an event at t=500 and a slower
board then delivers its hit at t=520, you have silently turned a coincidence into two singles.

Because each board emits in non-decreasing time order, once a board has delivered a hit at time
`t` it can never deliver anything earlier. So the minimum, over boards, of *the newest timestamp
each has delivered* is a floor under every hit still to come:

```
board 0 has delivered up to  t = 1000
board 1 has delivered up to  t = 1500
board 2 has delivered up to  t =  900   <-- the slowest board sets the limit
                                  ----
                build horizon =   900
```

An event is final only once its whole window sits below the build horizon, plus `guardTime` of
margin.
Two cases need care:

- **A board that has delivered nothing yet** has an *unknown* floor, not an absent one, so the
  horizon is forced to 0 and nothing is built until it speaks. Skipping such a board (as the
  offline builder can safely do, since a file with no data never gets any) lets the horizon run
  ahead and every hit that board later delivers arrives too late.
- **A board that stops delivering** would otherwise pin the horizon forever. After
  `stallTimeout` of no new data it is dropped from the minimum and building resumes. This is the
  one place data can be lost: a hit the board later delivers below an already-settled boundary is
  counted in `totalHitsLate` and discarded.

### Algorithm

```mermaid
flowchart TD
  A["SnapshotIndices()<br/>read every ring index once"] --> B["UpdateLiveness()<br/>mark boards active / stalled"]
  B --> C["PullNext() for each board with no front"]
  C --> D["PickEarliestBoard()<br/>linear scan over fronts"]
  D --> E{"front below settledBelow?"}
  E -- yes --> F["totalHitsLate++<br/>PullNext, re-pick"]
  F --> D
  E -- no --> G{"any front left?"}
  G -- no --> Z(["return"])
  G -- yes --> H["eventStart = earliest front"]
  H --> I{"isFinal?"}
  I -- yes --> L["open the event"]
  I -- no --> J["horizon = GetBuildHorizon()"]
  J --> K{"horizon clears<br/>eventStart plus guardTime?"}
  K -- no --> Z
  K -- yes --> L
  L --> M{"next front inside<br/>eventStart plus timeWindow?"}
  M -- yes --> N["append BuiltHit<br/>PullNext on that board"]
  N --> M
  M -- no --> O["settledBelow = eventStart + timeWindow"]
  O --> P["emit onEvent"]
  P --> D
```

The seed hit always joins its own event; later hits join while
`timestamp - eventStart < timeWindow`. The bound is **exclusive**, matching `Aux/EventBuilder`, so
the two builders agree hit for hit. `timeWindow = 0` means no event building: one hit per event.

The merge is a linear scan over one lookahead hit per board, not a priority queue. With at most 20
boards a scan is both faster and simpler — a heap needs side state tracking which sources are
currently in it, and that state has to be re-synchronised every time a board runs dry and refills,
which online is the normal case. `PickEarliestBoard()` is the only place that would change if the
board count ever grew enough to justify a heap.

### Reading one hit: `PullNext()`

1. Stop if the cursor has reached this pass's snapshot index.
2. Copy the slot, then **re-read the write index**. If the producer advanced by `size()` or more,
   the copy may be torn: skip forward to the oldest intact slot, add the skipped hits to
   `totalHitsDropped`, and retry. A `LeanHit` is 16 bytes and cannot be copied atomically, so this
   check is per copy, not once per drain.
3. Compare against that board's previous timestamp. A backwards step larger than `timeJump` is
   treated as the board's clock restarting and re-anchors the builder; a smaller one increments
   `monotonicityViolations`.

### Parameters

| Setter | Default | Meaning |
|--------|---------|---------|
| `SetTimeWindow(ns)` | 100 | Hits within this of the seed join the event. Exclusive bound. 0 = one hit per event. |
| `SetGuardTime(ns)` | 1000 | Extra margin beyond the window before an event is final. Clamped to at least `timeWindow`. More margin = more latency, more tolerance to jitter between boards. |
| `SetTimeJump(ns)` | 1e8 | A hit this far *below* the previous one from the same board means the clock restarted, not corruption. |
| `SetStallTimeout(ms)` | 500 | Wall-clock, not timestamps. A board whose ring has not advanced for this long is dropped from the build horizon. Must exceed the longest gap you expect between deliveries from your slowest board. |

`Reset()` must be called on ACQ start. `StartACQ()` restarts the board timestamp counter but does
not clear the host ring, so without it the builder sees pre-reset hits with huge timestamps ahead
of new hits near zero. `BuildEvents(true)` at end of run flushes whatever is left.

### Counters

`PrintStat()` prints these. The last three should be zero in a healthy run.

| Counter | Non-zero means |
|---------|----------------|
| `totalHitsDropped` | The ring lapped: the builder could not keep up, or was not called often enough. |
| `totalHitsLate` | Hits arrived below an already-settled boundary. Expected cause is a stalled board rejoining; raise `stallTimeout`. |
| `timeJumpEvents` | A board's clock restarted. Usually a missing `Reset()` on ACQ start. |
| `monotonicityViolations` | **Hits out of order within one board.** The merge assumes per-board time ordering; if this fires, the events are not trustworthy. |

### Assumptions and limits

- **Per-board timestamp ordering is load-bearing.** Documented in `format_RAW.md` and verified on
  ~23M hits of PHA / no-waveform data. Not yet verified for PSD multi-channel or the raw-blob path;
  `monotonicityViolations` is the tripwire.
- **Boards must share a clock and start together.** The builder normalises units (every timestamp
  is ns by the time it reaches the ring, scaled by that board's own `tick2ns`) but does not correct
  for a per-board time offset.
- **`EnDataReduction` firmware mode is incompatible.** Single-word events carry only a 32-bit
  reduced timestamp, which wraps every ~34 s at 8 ns/LSB, and `RawDecoder` passes it up as if it
  were the full 48-bit value.
- **`flagsHigh` is 0 in the `Minimum` and `MiniWithFineTime` formats** — those do not read the
  flags from the digitizer, so a pile-up cut would silently keep everything.
- The builder is **single-consumer**; only one thread may call `BuildEvents()` / `Reset()`. The
  `onEvent` vector is reused between events, so a consumer must copy anything it keeps.

### Testing

`Aux/testOnlineBuilder` verifies the builder without a digitizer:

```bash
make -C Aux tools

./Aux/testOnlineBuilder --selftest                        # the full ladder, non-zero exit on failure
./Aux/testOnlineBuilder --synth --boards 4 --dump         # synthetic multi-board data
./Aux/testOnlineBuilder --replay run_0_51554_000.sol --window 100000000
./Aux/testOnlineBuilder --threaded --boards 4             # pushers racing the drain; run under TSan
```

`--selftest` checks the streaming output against a simple sorted-vector reference builder, checks
that the result is identical for push chunk sizes of 1 / 17 / 1000 / all-at-once (which is what
really exercises the build horizon), forces a ring lap and verifies every hit is accounted for as
either built or dropped, and confirms that a board going silent does not freeze the build.

## Online Analyzer

The Analyzer window turns built events into histograms. It owns the event builder, the event ring
and two worker threads, and an analysis is a small Qt-free class that says what to plot.

### Control model

**Nothing is tied to ACQ start/stop.** If the window is not open, no builder exists and nothing
runs. When it is open, a single checkbox enables event building and analysis together, and while
that box is unticked the digitizers do not even fill their hit rings — so the feature costs the DAQ
read path one predictable branch and nothing else.

Toggling off stops the builder, flushes the tail through the analysis, clears the fill flag, and
clears the event ring and every hit ring. Toggling on clears again (now provably with no producer
running), resets the builder's cursors, then starts filling. The toggle is the only run boundary,
which is why there is no epoch or generation counter anywhere.

Restarting ACQ while the toggle is on is safe: the board timestamp counter restarts, the builder
sees a large backwards jump, and the `timeJump` rule re-anchors and counts it.

### Threads

```mermaid
flowchart LR
  H["per-board hitRing"] --> B["builder thread<br/>BuildEvents()"]
  B --> R["EventRing"]
  R --> A["analysis thread<br/>ProcessEvent()"]
  A --> C["atomic count arrays"]
  C --> G["GUI thread<br/>histogram widgets, 2 Hz"]
```

Two threads rather than one is what makes the ring earn its keep: if an analysis is slow, events
queue in the ring instead of the builder stalling and letting the per-board hit rings lap. Losing
events is recoverable; losing raw hits is not.

Ownership is strict, and that is what removes every lock:

| Thread | Owns |
|--------|------|
| builder | `OnlineEventBuilder` state — cursors, fronts, build horizon |
| analysis | the `EventRing::Reader`, the `Analysis` instance, its parameter variables |
| GUI | every Qt widget |

The only cross-thread paths are the lock-free `EventRing` and `Qt::BlockingQueuedConnection` calls
into the worker that owns the state. **That marshalling is the fence** — a parameter change runs on
the analysis thread between two `ProcessEvent()` calls, which is why an analysis can keep plain
`int` members with no atomics, and why there is no hand-rolled suspend/drain flag here.

### Never fill a histogram from a worker thread

`Histogram1D::Fill()` assigns a `QString` into a `QCPItemText` on every call. The refcount is
atomic but the d-pointer store is not, so a worker can free the buffer the GUI thread is reading in
`draw()`. `Histogram2D::Fill()` additionally walks `cutList` while the operator may be drawing a
cut. Both are use-after-free, not cosmetic.

So the registry accumulates into plain `std::atomic<uint32_t>` arrays on the worker, and only the
GUI thread publishes them into the widgets, through `Histogram1D::SetBinContents()` and
`Histogram2D::SetCellContents()`. An analysis holds `void *` handles it can position but never
draw on, so it cannot get this wrong.

(`SingleHistograms` still fills from its worker. That predates this and should eventually move to the
same discipline; do not copy it.)

### Writing an analysis

Drop one `.cpp` in `analyzers/`. No other file changes.

```cpp
#include "../Analysis.h"
#include <QSplitter>                       // Qt is allowed in an analysis (ABI v2)

class MyAnalysis : public Analysis {
  int digiA = 0, chA = 0;      // plain members: the host writes them on the analysis thread
  int hE = -1, hEE = -1;
public:
  void Declare(HistRegistry & reg, const AnalysisContext & ctx) override {
    QWidget * root = static_cast<QWidget *>( reg.WorkArea() );   // the canvas is YOURS
    if( root == nullptr ) return;          // headless driver: declare, do not arrange

    void * pA = reg.ChannelParam("Channel A", &digiA, &chA, nullptr);
    hE  = reg.Hist1D("Energy", "E [ch]", 512, 0, 30000, nullptr);
    hEE = reg.Hist2D("E vs E", "E(A)", "E(B)", 256, 0, 30000, 256, 0, 30000, nullptr);

    QSplitter * sp = new QSplitter(Qt::Horizontal, root);
    sp->addWidget(static_cast<QWidget *>( reg.View2(hEE) ));
    static_cast<QWidget *>( pA )->setParent(sp);      // or pass a QLayout as `placement`
  }

  void ProcessEvent(const BuiltHit * hits, int n, HistRegistry & reg) override {
    for( int i = 0; i < n; i++ ){
      if( hits[i].digi == digiA && hits[i].channel == chA ) reg.Fill1(hE, hits[i].energy);
    }
  }
};

ANALYSIS_ENTRY(MyAnalysis, "My Analysis");
```

Qt is fair game inside an analysis (`libQt6*` is a shared library, not a DAQ symbol) — splitters,
group boxes, buttons, even custom-painted widgets (no `Q_OBJECT`, hence no moc; use an existing
widget as the `connect()` context). What must stay host-built are the widgets that own thread
fences and board knowledge: the histograms and the channel pickers, returned as opaque handles.
`Hist1D`/`Hist2D`/`*Param` may also be called **during the run** — from a GUI callback the widget
exists on return, from `ProcessEvent()` the id is valid immediately and the widget appears at the
next publish tick.

`Fill1` and `Fill2` are named apart on purpose: 1D and 2D ids are separate spaces, so filling a 2D
histogram with a 1D call cannot silently land data in the wrong plot.

#### What a hit contains

`ProcessEvent` receives `n` hits **in ascending timestamp order**, so `hits[0]` is the earliest and
`hits[n-1].timestamp - hits[0].timestamp` is below the configured time window.

| `BuiltHit` field | |
|---|---|
| `timestamp` | `uint64_t`, ns |
| `fine_timestamp` | `uint16_t`, sub-tick time scaled by `tick2ns` (see `LeanHit.h`) |
| `energy` | `uint16_t` |
| `energy_short` | `uint16_t`, PSD only; 0 under PHA firmware |
| `sn` | `uint16_t`, board serial number |
| `digi` | `uint8_t`, the board number the GUI shows |
| `channel` | `uint8_t` |
| `flagsHigh` | `uint8_t`, quality flags — see `LeanHitFlag` in `LeanHit.h` |

`flagsHigh` carries `PileUp`, `EventSaturation`, `PostSaturation`, `ChargeOverflow`, `SCASelected`
and `FineTSValid`, so `if( hits[i].flagsHigh & LeanHitFlag::PileUp ) continue;` is the usual veto.
**But those bits are zero in the `Minimum` and `MiniWithFineTime` data formats** — the digitizer is
not asked for flags there — so a pile-up cut silently keeps everything. Check the data format
before relying on them.

#### What the host tells you

```cpp
struct AnalysisContext {
  int             nBoards;     // boards feeding the builder; dummies and unconnected are excluded
  const uint8_t * nChannels;   // nBoards entries; boards can differ
  uint64_t        timeWindow;  // the builder's window in ns, so dt binning can match
};
```

Note `nBoards` counts only real boards, so it is not necessarily `nDigi` — but `BuiltHit::digi` is
still the GUI's board number, so the two agree on labelling.

#### Full registry API

```cpp
void * WorkArea();                                                 // the analysis' canvas
int  Hist1D(name, xLabel, nBin, xMin, xMax, placement);
int  Hist2D(name, xLabel, yLabel, nX, xMin, xMax, nY, yMin, yMax, placement);
void * View1(id);                                                  // the plot as QWidget *
void * View2(id);
void Fill1(id, x);
void Fill2(id, x, y);
void * ChannelParam(label, int * digi, int * channel, placement);  // host builds the combo boxes
void * BoolParam(label, bool * value, placement);                  // host builds a checkbox
```

`placement` is an opaque `QLayout *` the widget is added to (null: place it yourself via
`View*()`). Parameters are written by the host on the analysis thread and **the histograms are
cleared whenever one changes**, so a plot never mixes counts from two different channel
selections. `SaveState()` / `LoadState()` round-trip the analysis' own state through a flat
key/value interface; the host keeps it in `analyzers/state/<name>.json`.

#### Claiming the host plumbing (ABI v3)

The event-builder controls are host-owned (they ride fences into the builder thread), but the
analysis decides whether they EXIST on its UI:

```cpp
reg.EnableControl();         // the "run" checkbox
reg.TimeWindowControl();     // spinbox, ns
reg.GuardFactorControl();    // spinbox; guard time is ALWAYS factor x window now
reg.StatusControl();         // the events/dropped/late label
reg.SetTimeWindow(10000);    // idle-only; keeps the (claimed, visible) spinbox in sync
reg.SetGuardFactor(5);
reg.SetWindowTitle("MUSIC - bar array monitor");
reg.ResizeWindow(1200, 900);
```

A claim reveals the widget and hands it over for placement — the host still owns it and parks it
back before destroying the work area, so a claimed widget can never die with the analysis that
merely displayed it. **Not claiming is the other half**: the control stays hidden, its value
sits at the host default unchanged, and if the ENABLE control is unclaimed the analysis simply
follows the main window's acquisition — it runs while ACQ runs and idles when ACQ stops (there is
no other switch, so one is never needed). `analyzers/MUSICAnalyzer.cpp` claims all four;
`analyzers/Coincidence.cpp` claims none and rides the DAQ.

The host window itself is pure bootstrap: Rescan / Rebuild / Reload and the compiler log. There
is no analysis selector — the alphabetically first `.so` in `analyzers/build/` **is** the
analysis; switching means renaming or removing plugin files and pressing Rescan.

#### Testing without a digitizer

An analysis can be driven over a `.sol` file or synthetic data with no hardware, no Qt and no GUI —
which also proves the registration works before you ever open the window:

```bash
make -C Aux tools

# real data
./Aux/testOnlineBuilder --replay run_0_51554_000.sol --window 100000000 \
                        --analysis "My Analysis" --chA 0 0 --chB 0 1

# synthetic two-board coincidences, when the real file has only one channel
./Aux/testOnlineBuilder --synth --boards 2 --coinc 20000 --seconds 1 --window 200 \
                        --analysis "My Analysis" --chA 0 0 --chB 1 0
```

It prints the declared histograms, the parameters, and a fill tally per histogram with means and
under/overflow counts — enough to see whether the analysis is doing what you expect.

Thread contract: `Declare()` and `LoadState()` run on the GUI thread with the workers stopped
(widgets may be created and arranged there); `SaveState()` runs on the GUI thread when the analysis
is deselected or the window closes; `ProcessEvent()`, `OnRunStart()` and `OnRunStop()` run on the
analysis thread. The host always destroys the work area **before** `DestroyAnalysis`, so a widget
callback can never fire on a dying window. Nothing an analysis implements is ever entered
concurrently with anything else it implements.

`analyzers/Coincidence.cpp` is the worked example in the new style: its own splitter layout, both
channels chosen at runtime, and a button that adds the tB − tA histogram mid-run and remembers it
for the next session.

#### What gets rebuilt

Only your file. Measured on this project:

| | recompiled | time |
|---|---|---|
| edit an analysis | 1 file | ~0.9 s |
| add an analysis | 1 file (+ qmake) | ~0.9 s |
| change `Analysis.h` | 7 files | ~20 s |

`qcustomplot.o` and the rest of the GUI are never touched; the 37 MB binary relinks in under a
second. You do still have to restart the DAQ to pick up the new binary — removing that is what the
eventual out-of-process `.so` analyzer is for, and why `Analysis.h` is kept free of Qt.

Three rules for `analyzers/`:

1. **Re-run qmake after adding a file.** `$$files()` is evaluated at qmake time, so
   `qmake6 -o Makefile SOLARIS_DAQ.pro && make`, not bare `make`.
   **After *removing* one, also force a relink** — `rm SOLARIS_DAQ && make`. qmake drops it from the
   object list, but the existing binary is newer than every remaining object, so `make` reports
   nothing to do and the deleted analysis stays linked in and still appears in the menu.
2. **Unique basenames.** `OBJECTS_DIR` is the project root, so `analyzers/Foo.cpp` produces
   `./Foo.o` and a clash with another source is silent.
3. **Never move `analyzers/` into a static library** without `-Wl,--whole-archive`. The linker
   discards unreferenced archive members, and every self-registration would vanish.

### Reading the status line

The window shows `totalHitsDropped`, `totalHitsLate`, `monotonicityViolations` and the reader's
`eventsDropped`. They exist so an operator can tell the online events are wrong:

| Non-zero | Means |
|---|---|
| hits dropped | the builder could not keep up and a hit ring lapped |
| late | hits arrived below an already-settled boundary; usually a stalled board rejoining |
| ring dropped | the analysis could not keep up — events lost, raw hits fine. This is the ring doing its job |
| **monotonicity** | **hits out of order within one board. The merge assumes per-board time ordering; if this fires, the events are not trustworthy** |

## Build

### Prerequisites

- **Ubuntu 24.04 LTS and 26.04 LTS — one source tree builds on both.**
  See [Ubuntu 24.04 and 26.04](#ubuntu-2404-and-2604) for the tested matrix.
- Qt6: `sudo apt install qt6-base-dev qt6-charts-dev`
- libcurl: `sudo apt install libcurl4-openssl-dev`
- CAEN FELib: CAEN_FELib v1.2.2+ (install first)
- CAEN Dig2: CAEN_DIG2 v1.5.3+
- ROOT — **only** for `Aux/EventBuilder`; the DAQ itself does not use it

> The Charts package is **`qt6-charts-dev`**. This file previously said
> `libqt6charts6-dev`, which does not exist on 26.04 (`Candidate: (none)`) and
> will fail the install with no hint that the name is simply wrong. Without it
> `qmake6` stops at `Project ERROR: Unknown module(s) in QT: charts`.

### Compile the DAQ

```bash
qmake6 SOLARIS_DAQ.pro
make
```

### Ubuntu 24.04 and 26.04

**The same source tree compiles on both releases, unmodified.** Verified
2026-10-02 by building this tree on each:

| | Ubuntu 24.04.5 | Ubuntu 26.04.1 |
|---|---|---|
| GCC | 13.3 | 15.2 |
| Qt | 6.4.2 | 6.10.2 |
| glibc | 2.39 | 2.43 |
| result | builds, 0 warnings | builds, 15 warnings |
| binary | 35.1 MB | 37.6 MB |

The 24.04 column was built in a clean `ubuntu:24.04` container against the
same CAEN libraries; the 26.04 column natively. The DAQ, `analyzers/`, and all
of `Aux/` (against ROOT 6.40) build on 26.04.

Reaching that point took **two one-line fixes**, both already applied below.
They are noted here because each looks removable and is not — both are real
defects that GCC 13 and Qt 6.4 happened to tolerate, and neither costs
anything on 24.04 (that column is still zero warnings with them in place).

**1. `ClassInfluxDB.cpp` needs `#include <sstream>`.**

```
error: variable 'std::istringstream iss' has initializer but incomplete type
```

GCC ≤13 pulled `<sstream>` in indirectly through another libstdc++ header.
GCC 15 tightened its internal includes, so it must be included explicitly.

**2. `RComboBox` in `CustomWidgets.h` needs `Q_OBJECT`.**

```
error: static assertion failed: No Q_OBJECT in the class passed to QObject::findChildren
```

Qt 6.10 asserts on this; earlier versions compiled it silently. **This was a
latent bug, not just a compiler complaint** — without `Q_OBJECT` the class has
no metaobject of its own, so every `findChildren<RComboBox*>()` in `scope.cpp`
and `digiSettingsPanel.cpp` was matching against `QComboBox`'s metaobject
rather than `RComboBox`'s. It now sits as the first line of the class body,
exactly as `RSpinBox` right below it already does.

Other things 26.04 changes, none of them blocking:

- `QCheckBox::stateChanged(int)` is deprecated → use `checkStateChanged()`.
  Several call sites in `digiSettingsPanel.cpp`.
- A locally **compiled** ROOT will not survive the 26.04 upgrade — resolute
  drops PCRE1 (`libpcre3`) entirely, and ROOT ≤6.32 dies with
  `libpcre.so.3: cannot open shared object file`. Use a 26.04 build such as
  ROOT 6.40. This affects `Aux/EventBuilder` only.

### Compile auxiliary tools

```bash
# First compile the main project to generate ClassDigitizer2Gen.o
cd Aux/

# EventBuilder (requires ROOT)
make EventBuilder

# Register and raw decode test
make test

# Online event builder test (no ROOT, no CAEN, no Qt - builds anywhere)
make tools
```

### Using CAENDig2.h

The CAENDig2.h header is not installed to the system include path by default. Copy it from the CAEN Dig2 source:

```bash
cp caen_dig2-vXXXX/include/CAENDig2.h /usr/local/include/
```

## Supported Firmware

Tested with:
- V2745-dpp-pha-1G / V2740-dpp-pha-1G
- V2745-dpp-psd-1G / V2740-dpp-psd-1G
- VX2730 DPP-PSD (firmware 2025052203+)

## Additional Features

### Analysis Working Directory

When the analysis path is set, the DAQ will:
- Save the expName.sh
- Save digitizer settings
- Load the Mapping.h from the working directory

### End Run Script

When a run stops, the DAQ executes the bash script at `scripts/endRunScript.sh`.

### Elog Template

What the DAQ posts to the elog at the start and the stop of a run is set by `elog.template`,
in the program directory next to `programSettings.txt`. It is re-read on every start and stop,
so it can be edited while the DAQ is running. If it is missing, the DAQ writes a default one at
startup; if it is missing or broken at run time, the DAQ falls back to a built-in text and says
so in the log panel, a bad template never stops a run from being logged.

The file has two sections:

```
#=== start Run
#Subject: Run-<RunIDStr>
#Category: Run
=============== Run-<RunIDStr>
<StartTime>
comment : <StartComment>

#=== stop Run
<StopTime>
FileSize (<Bd:SN>): <Bd:FileSizeMB> MB
comment : <StopComment>
```

- Every other line starting with `#` is a comment. Use `\#` for a line that really starts with a `#`.
- `#Subject:` and `#Category:` set the elog attributes of the start-run entry.
- `<Name>` is replaced by a variable, everything else is passed through, so HTML such as
  `<br />`, `<b>bold</b>` and `<font style="color : red;">red</font> ` keeps working.
  An unknown `<Token>` is left in the entry and reported in the log panel.
- Substituted values are HTML escaped, a comment like `rate < 5 & noisy` cannot break the entry.

Lines are repeated over the digitizers:

| the line holds | it is emitted |
|------|-------------|
| `<Bd:Something>` | once per digitizer (dummies are skipped) |
| `<Bd:Ch:Something>` | once per digitizer and channel |
| `<Bd3:Something>` / `<Bd3:Ch7:Something>` | once, for that board / channel |

Inside a repeated line, `<Bd>` is the board index and `<Ch>` the channel index.

| Scope | Variables |
|------|-------------|
| Run | `<ExpName> <ElogName> <RunID> <RunIDStr> <StartTime> <StopTime> <Duration> <StartComment> <StopComment> <RunComment> <DataFormat> <AutoRun> <FilePath> <NumberOfFile> <TotalFileSize> <TotalFileSizeMB> <TotalFileSizeByte> <NumberOfBoard> <Now> <Host>` |
| Board | `<Bd:SN> <Bd:Model> <Bd:FPGAType> <Bd:FPGAVer> <Bd:NChannel> <Bd:FileSize> <Bd:FileSizeMB> <Bd:FileSizeByte> <Bd:NumberOfFile> <Bd:FileName>` |
| Channel | `<Bd:Ch:TrigRate> <Bd:Ch:AcceptRate> <Bd:Ch:SavedCount> <Bd:Ch:Realtime>` |

Any board or channel register can be used as well, under its CAEN name as saved in the
`*XSetting_*.dat` file, e.g. `<Bd:TestPulsePeriod>`, `<Bd:Ch:TriggerThreshold>`,
`<Bd:Ch:ChRecordLengthT>`. Those come from the in-memory settings cache, not from a live read
of the hardware. The rates come from the last Scaler update.

## Known Issues

- The "Trig." Rate in the Scaler does not include the coincidence condition. This is related to the ChSavedEventCnt from the firmware.
- LVDSTrgMask cannot be accessed.
- CoincidenceLengthT not loaded.
- Sometimes the digitizer halts after the `/cmd/armacquisition` command (CAEN library issue).
- Event/Wave trigger source cannot be set as SWTrigger.
- After updating to CAEN_FELib v1.2.5 and CAEN_DIG2 v1.5.10, firmware versions before 202309XXXX are not supported.

## Design documents

`docs/` describes how the DAQ's subsystems work and why the choices are what they are.
`docs/README.md` is the index, and states the rules those documents follow.

| File | |
|------|--|
| docs/README.md | Index of the documents, and the principles they follow |
| docs/scalar.md | The scalar panel: update, Accepted-rate calculation, cost and rate ceiling |
| docs/issues.md | Open issues and behaviour not yet checked on hardware |
| docs/sol-file-format.md | The on-disk `.sol` data format, field by field, per data format |
| docs/experiment-workflow.md | `programSettings.txt`, the experiment-as-git-branch model, and the analysis folder |
| docs/run-lifecycle.md | What happens between Start and Stop, and which ordering is load-bearing |
| docs/threading-model.md | Every thread, what state it owns, and what is safe to call from where |
| docs/settings-system.md | `Reg` / `DigiParameters.h`, the settings panel, and the `.dat` file format |
| docs/online-analysis-design.md | Event builder, event ring, analyzer and plugin design decisions, with the measurements behind them |
| docs/plan-dummy-generator.md | Approved plan for making dummy digitizers generate synthetic signal |

## Wiki

https://fsunuc.physics.fsu.edu/wiki/index.php/FRIB_SOLARIS_Collaboration
