#ifndef ANALYZER_H
#define ANALYZER_H

#include <QCheckBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QMainWindow>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <atomic>
#include <memory>
#include <vector>

#include "Analysis.h"
#include "AnalysisPlugin.h"
#include "ClassDigitizer2Gen.h"
#include "DigiManager.h"
#include "CustomWidgets.h"
#include "EventRing.h"
#include "Histogram1D.h"
#include "Histogram2D.h"
#include "OnlineEventBuilder.h"

/// Online analyzer window.
///
/// Owns the event builder, the event ring, and two worker threads:
///
///   builder thread   timer -> BuildEvents()           -> EventRing
///   analysis thread  timer -> Reader drains EventRing -> ProcessEvent -> atomic counts
///   GUI thread              counts -> Histogram widgets, ~2 Hz
///
/// Two threads rather than one is what makes the ring earn its keep: if the analysis stalls,
/// events queue in the ring instead of the builder stalling and letting the per-board hit rings
/// lap. Losing events is recoverable; losing raw hits is not.
///
/// Nothing here is tied to ACQ start/stop. The enable checkbox is the only control, and while it
/// is off the digitizers are not even filling their hit rings (Digitizer2Gen::fillHitRing).
///
/// Every GUI-initiated change is a BlockingQueuedConnection into the worker that owns the state,
/// so the marshalling IS the fence — there is no hand-rolled suspend/drain flag anywhere.

//^============================================================ histogram registry

/// Implements HistRegistry over the Qt histogram widgets.
///
/// Counts live in plain atomic arrays written by the analysis thread; the widgets are only ever
/// touched from the GUI thread. This is not tidiness: Histogram1D::Fill() assigns a QString into a
/// QCPItemText, whose d-pointer store races the GUI thread's draw() and can leave it reading freed
/// memory. Histogram2D::Fill() additionally walks cutList while the operator may be editing it.
class QtHistRegistry : public HistRegistry {
public:
  QtHistRegistry(QWidget * plotParent, QGridLayout * plotLayout,
                 QWidget * ctrlParent, QVBoxLayout * ctrlLayout,
                 DigiManager * digiManager, const std::vector<int> & boardIndex);

  //---- HistRegistry, called from Declare() on the GUI thread
  int  Hist1D(const char * name, const char * xLabel,
              int nBin, double xMin, double xMax, int row, int col) override;
  int  Hist2D(const char * name, const char * xLabel, const char * yLabel,
              int nX, double xMin, double xMax,
              int nY, double yMin, double yMax, int row, int col) override;
  void ChannelParam(const char * label, int * digi, int * channel) override;
  void BoolParam(const char * label, bool * value) override;

  //---- HistRegistry, called from ProcessEvent() on the analysis thread
  void Fill1(int id, double x) override;
  void Fill2(int id, double x, double y) override;

  /// True while the analysis worker may be running, and therefore while h1/h2/chanWidget/flagWidget
  /// may be INDEXED by `ProcessEvent`. Set before the workers start, cleared after they are parked
  /// (`Analyzer::SetEnabled`), both on the GUI thread.
  ///
  /// WHY THIS EXISTS (P37, 2026-12-14). master:d1236b7 replaced these `std::vector`s with a
  /// fixed-capacity `SlotList` because a `push_back` during a concurrent read reallocates the
  /// internal pointer array. On THIS branch that race is not reachable: `Analysis.h` requires
  /// Declare() on the GUI thread WITH THE WORKERS STOPPED, and the only two callers of
  /// SelectAnalysis() (the constructor and Reload(), which calls SetEnabled(false) first) honour
  /// it. So SlotList would harden a path that does not exist here, and was NOT ported.
  ///
  /// What WAS done is make the precondition impossible to break silently. Before this flag the
  /// guarantee existed only as a sentence in a header, which is precisely how `digiMTX` ended up
  /// "documented in three files and never locked" (AGENT.md 38 / update_from_master 2l) -- except
  /// inverted: there protection was claimed and absent; here it is real and merely INVISIBLE, and
  /// an invisible invariant is one deleted `BlockingQueuedConnection` away from being a
  /// use-after-free that no test covers. A declaration that arrives while sealed is now REFUSED
  /// and logged rather than racing.
  bool IsSealed() const { return sealed.load(std::memory_order_acquire); }
  void Seal()   { sealed.store(true,  std::memory_order_release); }
  void Unseal() { sealed.store(false, std::memory_order_release); }

  //---- GUI thread only
  void Publish();      ///< counts -> widgets
  void ClearCounts();  ///< zero everything; used when a parameter changes
  void Destroy();      ///< delete every widget this registry created

  /// Re-read a widget's binning after a right-click rebin and resize/zero its counters. Without
  /// this the counters stay on the binning the analysis declared while the widget moves to the
  /// new one, and the plot shows counts binned against the wrong axis. Must run with the analysis
  /// worker parked -- Analyzer wires it through a BlockingQueuedConnection, as it does for the
  /// channel pickers.
  void Resize1(int id);
  void Resize2(int id);

  int  NumH1() const { return (int) h1.size(); }
  int  NumH2() const { return (int) h2.size(); }
  Histogram1D * Widget1(int id) const { return ( id >= 0 && id < (int)h1.size() ) ? h1[id]->w : nullptr; }
  Histogram2D * Widget2(int id) const { return ( id >= 0 && id < (int)h2.size() ) ? h2[id]->w : nullptr; }

  /// Widgets the host built for declared parameters, so the window can wire them up.
  struct ChanWidget { RComboBox * cbDigi; RComboBox * cbCh; int * digi; int * ch; };
  std::vector<ChanWidget> chanWidget;
  std::vector<QCheckBox *> flagWidget;
  std::vector<bool *>      flagValue;

private:
  struct H1 {
    Histogram1D * w = nullptr;
    int nBin = 0; double lo = 0, hi = 0, dx = 1;
    std::unique_ptr<std::atomic<uint32_t>[]> c;
    std::atomic<uint64_t> total{0}, under{0}, over{0};
  };
  struct H2 {
    Histogram2D * w = nullptr;
    /// The widget's real cell grid, not the bin count the analysis asked for. See
    /// Histogram2D::GetCellGeom(): Rebin() adds two guard cells and coordToCell spreads the range
    /// over nx-1 intervals, so binning over the requested count draws everything on the wrong
    /// scale. Cached here so Fill2() never touches the widget from the analysis thread.
    Histogram2D::CellGeom g;
    std::unique_ptr<std::atomic<uint32_t>[]> c;
    std::atomic<uint64_t> total{0}, out{0};
  };

  std::vector<std::unique_ptr<H1>> h1;
  std::vector<std::unique_ptr<H2>> h2;
  std::vector<uint32_t>            scratch;   ///< GUI thread only
  std::atomic<bool>                sealed{false};
  /// Refuse a declaration that arrives while the analysis thread may be indexing. Returns true when
  /// the caller should ABORT the declaration. Loud rather than silent: a missing histogram is a
  /// wrong-looking plot, and the log line says why. Returns -1 from Hist1D/Hist2D, which analyses
  /// already handle (Fill1/Fill2 bounds-check the id), so the failure degrades to a dropped plot
  /// instead of taking the DAQ down -- the same policy as a plugin .so that fails to load.
  bool RefuseIfSealed(const std::string & what);

  QWidget      * plotParent;
  QGridLayout  * plotLayout;
  QWidget      * ctrlParent;
  QVBoxLayout  * ctrlLayout;
  DigiManager * digiManager;
  std::vector<int> boardIndex;   ///< view position -> DigiManager board index
};

//^============================================================ workers

/// Events per BuildWorker/AnaWorker batch. Bounded, so a GUI call queued to the worker (the
/// parameter fence) waits at most one batch. A caller that must reach the END of the stream --
/// AnaWorker::Stop -- loops until a batch comes back short of this, which is how it knows it drained
/// everything rather than just the last batch it happened to ask for.
static constexpr long AnalyzerBatch = 20000;

/// Drains the per-board hit rings into the event ring. Owns all OnlineEventBuilder state.
class BuildWorker : public QObject {
  Q_OBJECT
public:
  explicit BuildWorker(OnlineEventBuilder * builder) : eb(builder) {}
public slots:
  void Init();                 ///< create the timer on THIS thread
  void Start(int periodMs);
  void Stop();                 ///< stop, then one final BuildEvents(true) to flush the tail
  void Tick();
private:
  OnlineEventBuilder * eb;
  QTimer * timer = nullptr;
  /// P39b: between Start and Stop. A re-run queued by Tick() and delivered after Stop() must do
  /// nothing -- Stop() has already flushed the tail, and building again after that is not merely
  /// wasted work, it runs against a builder the analysis side has started to drain.
  bool running = false;
  bool rerunQueued = false;    ///< at most one immediate re-run in flight
};

/// Drains the event ring through the selected analysis.
class AnaWorker : public QObject {
  Q_OBJECT
public:
  explicit AnaWorker(EventRing * r) : ring(r) {}
  EventRing::Reader reader;
public slots:
  void Init();
  void Start(int periodMs);
  void Stop();                 ///< drain whatever is left, then OnRunStop
  void Tick();
  void SetAnalysis(Analysis * a, QtHistRegistry * r);
  /// Apply a parameter change on this thread, which is what makes the plain int members safe.
  void ApplyChannel(int * digi, int * channel, int d, int c);
  void ApplyFlag(bool * value, bool v);
private:
  long Drain();                  ///< one batch; returns the events processed
  /// P39b: same pair as BuildWorker, same reason.
  bool running = false;
  bool rerunQueued = false;
  EventRing      * ring;
  Analysis       * ana = nullptr;
  QtHistRegistry * reg = nullptr;
  QTimer         * timer = nullptr;
  std::vector<BuiltHit> scratch;
};

//^============================================================ the window

class Analyzer : public QMainWindow {
  Q_OBJECT
public:
  Analyzer(DigiManager * digiManager, unsigned int nDigi, QMainWindow * parent = nullptr);
  ~Analyzer();

private:
  void BuildViewList();
  std::vector<DigiHitView> MakeViews() const;
  void RescanPlugins();
  void SelectAnalysis(const QString & name);
  void Rebuild();
  void Reload();
  void Log(const QString & text, bool isError = false);
  void SetEnabled(bool on);
  void UpdateStatus();

  DigiManager * digiManager;
  unsigned int     nDigi;
  std::vector<int> boardIndex;      ///< view position -> DigiManager board index, dummies excluded
  std::vector<uint8_t> nChannels;

  std::unique_ptr<OnlineEventBuilder> eb;
  std::unique_ptr<EventRing>          ring;
  Analysis       * analysis = nullptr;
  QtHistRegistry * registry = nullptr;
  AnalysisPlugin   plugin;                 ///< owns the dlopen handle of the loaded analysis
  std::vector<AnalysisPlugin::Info> found; ///< what the last scan saw
  QString          pluginDir;
  QProcess       * builder = nullptr;      ///< runs make for the Rebuild button

  QThread     * buildThread = nullptr;
  QThread     * anaThread   = nullptr;
  BuildWorker * buildWorker = nullptr;
  AnaWorker   * anaWorker   = nullptr;
  QTimer      * replotTimer = nullptr;

  QCheckBox      * chkEnable;
  RComboBox      * cbAnalysis;
  QPushButton    * bnRebuild;
  QPushButton    * bnReload;
  QPushButton    * bnRescan;
  QPlainTextEdit * logPane;
  RSpinBox    * sbTimeWindow;
  RSpinBox    * sbGuardTime;
  QLabel      * lbStatus;
  QGroupBox   * plotBox;
  QGridLayout * plotLayout;
  QGroupBox   * ctrlBox;
  QVBoxLayout * ctrlLayout;

  bool isSignalSlotActive = true;
};

#endif
