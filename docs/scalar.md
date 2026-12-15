# Scalar panel

How the scalar update works, how the Accepted rate is calculated, what it costs, and which
process owns each number.

The DAQ runs in two modes and the scalar is the one place where they are **not** the same code
path. Both modes compute the same quantity from the same formula, but from a counter that lives in
a different process; that split is the reason most of this document is written the way it is.

---

## How it works

There are two update paths.

**Standalone** — the GUI owns the digitizer handles. `scalarThread` (a `TimingThread`, 2 s default)
fires `TimeUp`, connected directly to `MainWindow::UpdateScalar` (`mainwindow.cpp:129`), so the slot
**runs on the GUI thread**. Per tick, per board: `DigiManager::GetScalarSnapshot()`
(`DigiManager.cpp:559`), then the Accepted rate for every channel, then `setText` on two line edits
per channel and the file-size label.

**Broker mode** — the GUI holds no digitizer handle. The broker's own
`BrokerServer::ScalarBroadcastLoop()` (`BrokerServer.cpp:795`) wakes every 100 ms and calls
`PublishScalar(i)` (`:852`) once per `scalarIntervalSec` (`DEFAULT_SCALAR_INTERVAL_SEC`, 2 s) per
board; that packs `PUB_SCALAR` and publishes it. The client stores it under
`DigiManager::Client::scalarMutex`, and the GUI's `scalarThread` still ticks and still calls
`UpdateScalar()`, but in this mode `GetScalarSnapshot()` only `memcpy`s the cached arrays. **No GUI
tick touches the board in broker mode.**

Per tick in both modes:

1. returns at once if `digiManager` is null, the scalar window was never created, or it is hidden
   (`mainwindow.cpp:1568-1571`); see *Known gaps*;
2. per board: the snapshot (above), then Accepted for every channel, then the two line edits and the
   file-size label;
3. one Influx POST for all boards, if Influx is configured and `scalarOutputInflux` is set;
4. `UpdateStatus()` on the settings panel and `UpdateThreshold()` on the SOLARIS panel, if open.
   `UpdateStatus()` → `UpdatePanelFromMemory(true)` paints the 19 LEDs, 7 ACQ bits and the ADC
   temperatures **from the same snapshot** and then returns before touching any parameter, so it
   costs `GetScalarSnapshot()` and no extra board read in either mode.

Each board has two columns:

| Column | Meaning | Source |
|---|---|---|
| **Triggers [Hz]** | how often the channel's discriminator fires, before any coincidence | the board's `SelfTrgRate` parameter |
| **Accepted [Hz]** | how many hits per second actually reach the PC, after any hardware coincidence/veto | counted on the PC, see below |

The same numbers go to Influx as `Rate` and `AccpRate`, and to the elog as `<Bd:Ch:TrigRate>` and
`<Bd:Ch:AcceptRate>`.

The poller is started by `OpenScaler()` and by `StartACQ()`, and stopped when the digitizers close.
**The scope neither starts nor stops it:** the scope's `TellACQOnOff` only flips the scalar's
"ACQ On/Off" label, so during a scope run the scalar updates only if its window is open.

---

## How Accepted is calculated

**In one sentence:** count the hits the PC receives on each channel, and every 2 s divide the
increase in that count by the host time that passed.

**1. Counting.** Every time `Digitizer2Gen::ReadData()` gets a hit, it pushes it into that channel's
ring buffer, `ringBuffer[ch]`. The ring's write index is a running total of every hit ever pushed on
that channel. It only goes up: `push()` stores into slot `writeIndex % N` but increments
`writeIndex` itself with no modulo, and `index()` returns that raw value (`RingBuffer.h:22-35`). So
when the ring laps, old hit *data* is overwritten but the *count* keeps going: 0, 1, …, 10 000,
10 001, …. `GetAcceptedCount(ch)` (`ClassDigitizer2Gen.h:222`) returns it; `ReadData()` does no
extra work for it.

- Overflow: `writeIndex` is `std::atomic<unsigned long>`, 64-bit on Linux.
- Reset: `RingBuffer::clear()` sets the index back to 0, but nothing calls it on `ringBuffer[ch]`. If
  something ever does, the "count went down" rule below turns it into one 0 reading, not a garbage rate.
- `index()` is read with `memory_order_acquire` against the producer's `release` store, so a consumer
  that sees count N sees the contents of slot N.

**2. Which process counts.** The counter above is per-process, and in broker mode the GUI's
`Digitizer2Gen` objects are `SetDummy()` placeholders (`DigiManager.cpp:62,101`) whose ring never
fills. So:

| Mode | Who counts | Why not the other |
|---|---|---|
| **broker** | `BrokerServer::PublishScalar` counts **its own** `GetAcceptedCount(ch)` and ships the rate as a float in `PUB_SCALAR` | A GUI-side count would read 0 (placeholder ring), or under-count above ~10 kHz/channel because the client ring is capped at 1000 hits per channel per publish. Both are plausible-looking wrong answers |
| **standalone** | `UpdateScalar` counts `digiManager->GetRingBuffer(i,ch).index()` on the GUI thread | There is no broker to ask |

The **formula is shared** — `AcceptRateFromDelta()` in `core/macro.h:157` — so the two modes cannot
drift apart. Only the counter's location differs.

**3. Rate.** For each board:

```
now      = steady_clock (PC time), read once per board, AFTER the snapshot
dt       = now - oldAcceptedTimeNs[board]
for each channel:
  count  = accepted count (which process, above)
  rate   = (count - oldAcceptedCount[board][ch]) / dt      [Hz]
  oldAcceptedCount[board][ch] = count
oldAcceptedTimeNs[board] = now
```

The rate is shown as 0 when:

- it is the first tick after start-run or after opening the digitizers. There is no starting point
  yet; this tick only records one. `oldAcceptedTimeNs` is reset to 0 at `mainwindow.cpp:92,567,933,974`;
- less than 1 s has passed since the last tick;
- the count went down (should not happen; it is a safety check).

**4. Why the PC clock, not the board's real-time counter.** The hits are counted when they arrive at
the PC. The board's `ChannelRealtime` belongs to the stats snapshot, not to the moment the hits were
read, so the PC clock is the matching time base.

**Why not the board's saved counter.** The board's `SAVED_EVENT_CNT` counts an event **before** the
coincidence check. Measured on the test station with ch0 gated on TRG-IN coincidence
(`WaveTriggerSource=TRGIN`, ch0 -> ITLA -> TRG-OUT -> TRG-IN), gating ch0 to near-zero triggers:

| ch | Triggers | board saved counter, tick by tick | Accepted (new) | Accepted (old formula) |
|---|---|---|---|---|
| 0 (gated) | 16 Hz | 34 → 68 → 102 → 135 (climbing) | **0.0** | 16.2 Hz |
| 52 (control) | 11 Hz | 25 → 48 → 71 → 94 | 10.5–11.4 | ~11 Hz |

The gated channel is the whole point: the board kept counting events it then rejected, and the old
formula reported them as accepted — **16.2 Hz on a channel delivering no hits at all**. The ungated
channel is the control; it must not change. The board counter is still read: the elog's `<Bd:Ch:SavedCount>` and
`<Bd:Ch:Realtime>` use it, and both are kept current in broker mode too (`mainwindow.cpp`, the
`oldSavedCount` / `oldTimeStamp` writes outside the mode split) so those tokens do not stick at zero.

**Things to know**

- **Short-term lumpiness.** The board sends data in batches, so a single 2 s reading can be a little
  off. The average is right.
- **Readout ceiling.** Accepted can only count hits the PC has read. If the board produces more than
  one readout thread can take, Accepted shows the readout rate, which is what was really received.
- **No run, no count.** Accepted is 0 when no run is going (`ReadData` is not running).
- **File errors do not lower it.** If saving to disk fails, the hits were still received, so they
  still count. The DAQ log warns about file errors separately.
- **Hidden window.** While the scalar window is hidden, `UpdateScalar` returns early and the
  standalone baseline is not updated. The first reading after reopening is the average over the whole
  hidden time. In broker mode this does not apply: the broker keeps publishing and the baseline
  advances there regardless of the window.

---

## Cost per tick

The standalone cost is dominated by the per-channel `ReadValue` calls inside
`GetScalarSnapshot()` — three per channel (`ChannelRealtime`, `SelfTrgRate`, `ChannelSavedCount`),
each a blocking FELib control round-trip of ~0.18 ms, so ~35 ms per 64-channel board per tick. The
board status footer adds `LED_status`, `ACQ_status` and the ADC temperature reads.

The Accepted calculation itself is negligible against that: it is one atomic load and one
floating-point divide per channel, sub-microsecond for the whole board.

In broker mode the GUI tick costs nothing but `memcpy`, and the ~35 ms of reads is paid once per
board by the broker's scalar thread instead — off every client's GUI thread, and shared by all
clients. That is the main thing the split buys.

Not included:

- **Influx**: skipped entirely when not configured. With a server, one POST of ~2560 lines
  (~115 KB) is estimated at 10–30 ms on a LAN (not measured). A dead server is capped by the curl
  timeout, 1 s connect / 3 s total (`ClassInfluxDB.cpp`).
- **A dead or unplugged board**: each of its reads waits the CAEN timeout, so in standalone the GUI
  freezes for ~192 × timeout per tick; in broker mode the *broker* freezes and every client's scalar
  simply stops updating.
- The board has been seen not to answer `/cmd/armacquisition`, with the call blocking indefinitely.
  It answered normally afterwards. Cause unknown.

---

## Accepted rate ceiling

Accepted counts hits the PC actually read, so it is bounded by the readout thread, not by the
counter and not by the network. Measured on VX2745 over 10 GbE with the internal test pulse
(ch 1-63; ch0 and ch52 untouched), 4 s per step, rates taken from the second half:

| Case | Max Accepted per board |
|---|---|
| Minimum format (app default), not saving | **7.37 M hits/s** |
| Minimum format, saving to file | **7.1 M hits/s** |
| Everything format, `WaveSaving = OnRequest` (normal: no traces sent outside the scope) | same as Minimum (checked to 3.2 M/s) |
| Everything format, `WaveSaving = Always`, 32 µs traces | **~14.6 k hits/s** |

Below the ceiling, Accepted matched the board's saved rate within ~0.5%, up to 6.2 M hits/s. Above
it, Accepted stays flat while the board keeps saving more. If that lasts, the board's buffer fills
and the board drops events itself (Saved < Triggers).

Minimum format costs ~136 ns per `ReadData()` call. With traces, every trace is unpacked and copied;
that run already moved ~1.9 Gb/s, more than a 1 Gb link could carry.

**In broker mode there is a second, lower ceiling on what a *client* can be shown**, and it is a
routing limit rather than a hardware one: `PublishHitSummaries` batches at most 1000 hits per
channel per publish, every 100 ms. The scalar number is not affected — it is computed broker-side
from the broker's own ring — but a client-side histogram fed by published hits saturates at
10 kHz/channel.

---

## Window layout

`SetUpScalar()` (`mainwindow.cpp:1461`) adds every line edit and label as a direct child of the
`scalar` widget, into one `QGridLayout` with spacing 0. `CleanUpScalar()` (`:1542`) deletes them and
re-creates the set for the new board count; `leTrigger` / `leAccept` / `lbFileSize` are cleared,
never deleted through.

This is the layout master replaced: master puts each column in its own container widget, because Qt
paints sibling widgets with one recursion level per sibling
(`QWidgetPrivate::paintSiblingsRecursive`) and with all ~128 line edits per board plus labels under
one parent, 16 or more boards overflow the default 8 MB stack and segfault on the first paint.
**This branch has that defect.** It has not been reproduced here — it needs 16 boards, and this bench
has one — so it is stated as a known upstream fix that has not landed, not as a measured crash.
Adopting it means changing `SetUpScalar`/`CleanUpScalar` together; the row-alignment details (containers
added `Qt::AlignTop`; channel-number labels fixed to a `QLineEdit`'s height so row *ch* lines up with
row *ch* of every board, including a 32-channel board beside 64-channel ones) come with it.

---

## What CAEN_FELib tolerates (measured)

Measured with raw FELib calls (no app code), each phase run serialized as a control and then fully
concurrent, 60 s per phase, 8 threads:

| Phase | errors | wrong values | data anomalies |
|---|---|---|---|
| GetValue, all threads on one handle | 0 | 0 | – |
| GetValue, one child handle per thread | 0 | 0 | – |
| ReadData(ep) + ReadData(stats) + 8 × GetValue + SetValue, test pulse on | 0 | 0 | 0 (1.8 M hits) |

- No corruption or deadlock with concurrent calls on one connection. This is evidence, not proof:
  races are probabilistic.
- Concurrent `GetValue` is only ~7–17% faster than serialized (~1200/s): **FELib queues control
  calls per connection.** Extra threads do not read one board faster; only separate boards
  (separate connections) run in parallel.
- `ReadData(stat_handle)` returns instantly (3.6 M calls/s, no timeouts): a local snapshot, not a
  network read.
- The FELib header says `SetReadDataFormat` is not thread safe on the same handle, and
  `Open`/`Close` are not thread safe at all.

These were measured on the shared code path, which both branches use, so they apply here. What they
were measured *for* differs: on master they justify leaving `ReadStat()` on the GUI thread. On this
branch the standalone reads are serialised by `DigiManager::digiMutex[d]` instead, and the broker's
scalar thread is a separate process entirely.

---

## Constraints on moving the scalar reads off the GUI thread

**Provenance of the numbers in this section:** the ~0.18 ms `GetValue` cost, the ceiling table and
the FELib concurrency table are measurements of the shared code path (same `Digitizer2Gen`, same
board family), taken upstream. **The per-tick cost of `GetScalarSnapshot()` on *this* branch has not
been re-measured** — it has 3 reads per channel plus 9 board-level reads where the upstream path had
one `ReadStat()` plus 64, so the shape of the cost is different even though the unit cost is not.
Treat ~35 ms as an extrapolation, and measure it before using it to justify a threading change.

Standalone's scalar reads run on the GUI thread. Each of the following is safe only because of that,
and becomes a problem if the reads move — and note that `GetScalarSnapshot()` already holds
`digiMutex[d]`, which is the same mutex the read loop holds while blocked in `ReadData()`, so a
naive move deadlocks rather than speeding anything up.

- **`chValue` is a `std::string` cache** written by `ReadValue()`. One writer thread plus one reader
  is a torn read at worst: rate strings fit the SSO buffer, and only long error strings use the heap.
  **Two writers can double-free**, and there are other writers of the same entry —
  `DigiManager::ReadAllSettings()` rewrites it, called from the scope (`scope.cpp:124`) among others.
  → A worker must read into its own snapshot and let the GUI thread write `chValue`.
- **The scope reads the trigger rate live.** If it read from memory instead, something would have to
  refresh memory during scope runs; the scalar is not tied to the scope.
- **Start-run re-configures the stats handle.** `SetDataFormat()` calls `SetReadDataFormat()`, which
  must not overlap another call on that handle. Keeping both on the GUI thread is what guarantees
  that; do not move either onto a worker.
- **`hit` lives for the life of the digitizer object.** `SetDataFormat()` creates it once and
  re-calls `Hit::SetDataType()`, which zeroes the fixed probe arrays instead of reallocating them.
  The raw buffer is allocated on first Raw use and kept. So `hit->dataType` can be read from another
  thread across a start-run (re-calling `SetDataType()` is clean under ASan/UBSan).
- The lightest async design is **one** worker for all boards, not one per board. FELib serializes per
  connection anyway; the only gain is that a dead board cannot freeze the GUI. Broker mode already
  achieves that gain by putting the reads in another process.

`Digitizer2Gen::ReadStat()` still exists but **has no caller in the scalar path on this branch** —
the scalar reads named parameters through `GetScalarSnapshot()`. `ReadStat()` fills
`realTime/deadTime/liveTime/triggerCount/savedEventCount` from the stats endpoint and is reachable
today only from `Aux/test.cpp`. Under Raw it returns early without reading: the DAQ thread's decoder
already fills those five arrays from time-counter events, and a second writer would race it.

---

## Known gaps

- **Closing the scalar window stops the Influx stream.** `UpdateScalar` returns before the POST when
  the window is hidden. The fix needs no threading: compute the rates and post before the visibility
  check, and skip only the `setText` calls.
- **A dead board freezes the GUI** (standalone) for ~192 CAEN timeouts per tick.
- **`SOLARISpanel::UpdateThreshold()` is a blocking read on the GUI thread**, and is called from the scalar tick whenever the SOLARIS panel is open. It loops over every setting item × every mapped detector × its channels and calls `digiManager->ReadValue(SelfTrgRate, ch)` each time (`SOLARISpanel.cpp`). In standalone that is a live FELib round-trip per call; in broker mode it is a REQ/REP to the broker per call, which is worse than using the `PUB_SCALAR` payload the client already has. Master's gap list does not contain this — it names `UpdateStatus()`, which is cache-backed here.
- **The scalar stack-depth defect in *Window layout* above** — unadopted, unreproduced.

> Master's list of gaps includes "`UpdateStatus()` is a blocking hardware read on the GUI thread".
> **That gap does not exist on this branch in either mode** — the status-only path reads the cached
> snapshot. Do not re-add it here.
