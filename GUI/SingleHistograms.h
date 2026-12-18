#ifndef SINGLE_SPECTR_H
#define SINGLE_SPECTR_H

#include <QMainWindow>
#include <QLabel>
#include <QPushButton>
#include <QCheckBox>
#include <QLineEdit>
#include <QGridLayout>
#include <QVBoxLayout>
#include <QGroupBox>
#include <QVector>
#include <QRandomGenerator>
#include <QElapsedTimer>

#include <atomic>
#include <memory>
#include <vector>

#include "macro.h"
#include "ClassDigitizer2Gen.h"
#include "DigiManager.h"
#include "CustomThreads.h"
#include "CustomWidgets.h"
#include "Histogram1D.h"
#include "Histogram2D.h"
#include "RateStore.h"
class RateMonitor;   // P22: created lazily by the Rate Monitor button, owned by this class
class InfluxDB;      // not owned -- MainWindow's singleton, may be null

class HistWorker; // Forward declaration

#define MaxNumberOfPane 16 // the biggest split is 4x4

//^====================================================
//^ One cell of the histogram grid. The plot widget itself is NOT owned here;
//^ hist[][] / hist2D[] own them and a pane only mounts one at a time.
//^====================================================
struct HistPane{
  QWidget     * box;         // container added to histLayout
  QVBoxLayout * boxLayout;   // index 0 = header row, index 1 = plot (or placeholder)
  QLabel      * placeholder; // shown when the pane has no source
  RComboBox   * cbDigi;
  RComboBox   * cbCh;
  int digiID;                // -1 = empty pane
  int chID;                  // -1 = empty; == GetNChannels(digiID) => 2D overview
  int savedDigiID;           // remembered while the pane is hidden by a smaller split
  int savedChID;
};

//^====================================================
//^====================================================
class SingleHistograms : public QMainWindow{
  Q_OBJECT

public:
  SingleHistograms(DigiManager * digiManager, unsigned int nDigi, QString rawDataPath, QMainWindow * parent = nullptr);
  ~SingleHistograms();

  void ClearInternalDataCount();

  /// ------------------------------------------------------------ instantaneous rates (P21)
  /// SingleHistograms is the ONE owner of the RateStore. The adopted Histogram1D/2D widgets carry the
  /// display (TotalEntryLabel, gate labels) but never time anything themselves -- see the comment on
  /// Histogram1D::SetDisplayRate. Until this class sampled the store, every rate control in the
  /// widgets was live and silently did nothing (update_from_master.md 2t); SampleRates() is the
  /// owner that was owed.
  ///
  /// Key of a channel's total-entry counter, or empty if there is no such histogram. Public so a
  /// later consumer (the RateMonitor window, P22) can read the same key rather than invent one.
  QString TotalRateKey(int d, int ch) const;
  /// Mark a channel as watched by something OUTSIDE the pane grid, so its rate is sampled even
  /// when it is not mounted. GUI-thread only: it snaps the fill cursor. The monitor window is the
  /// only caller today; without a monitor the flag stays false everywhere and behaviour is exactly
  /// "sample what is mounted".
  void SetMonitorSelected(int d, int ch, bool on);
  /// The trailing averaging window for EVERY instantaneous number in the app.
  void SetRateTimeBase(int ms);
  int  RateTimeBase() const { return rateBaseMs; }

  /// ------------------------------------------------------------ the Rate Monitor window (P22)
  /// master keeps SampleRates() and rateStore PUBLIC precisely because RateMonitor reaches into
  /// them: the monitor is PART OF the sampling clock (it pumps the store on its own tick so a trace
  /// point and a histogram label are the same sample, not two) and it lists live keys to fill its
  /// picker. Making them private would need a forwarding method per read -- more public API for the
  /// same coupling, and easier to get out of step. GUI thread only.
  void SampleRates();
  RateStore rateStore;
  /// MainWindow's InfluxDB singleton + database name. Either may be null/empty -- the monitor's
  /// "Influx out" checkbox self-disables with an explanatory tooltip rather than silently doing
  /// nothing. Called from SetupInflux as well as at window creation, because Program Settings can
  /// (re)configure the database mid-session while a monitor is already open.
  void SetInflux(InfluxDB * db, const QString & database);
  /// the monitor's "Influx out" preference, flipped by its own checkbox
  void SetInfluxOut(bool on);
  // void SetFillHistograms(bool onOff) { fillHistograms = onOff;}
  // bool IsFillHistograms() const {return fillHistograms;}

  void LoadSetting();
  void SaveSetting();

  /// ------------------------------------------------------------ settings json (P21)
  /// Ported from master's tip (`b275b6f` introduced the layer, `9cf6f54` finished it), with the
  /// broker abstraction translated in: master calls `digi[i]->`, we call `digiManager->Get*(i,)`.
  /// The saved format is HistogramSettings.**json**; a legacy .txt is migrated once and REMOVED
  /// -- see LoadSetting's migration branch, which is a deliberate deviation from master's
  /// `legacy.rename(... .bak)` (Ryan, 2026-12-17).
  /// The write is built on the GUI thread and flushed on a one-shot thread, so NFS never hitches
  /// the plots; the dtor and the migration use the BLOCKING flush because they must not return
  /// before the file is durable.
  QByteArray buildSettingsJson();
  void writeJsonAsync(const QByteArray & data);
  void onWriteDone(bool ok);
  void markSettingsDirty();
  void autoSaveTick();
  /// false = the file could not be written. Master ignores its own failure beyond a printf; the
  /// migration needs to know, because it must not delete the txt unless the json landed.
  bool flushSettingsBlocking();
  /// The frozen pre-json .txt reader. Returns false if the file could not be read OR never
  /// reached its `##==========` terminator -- i.e. a truncated or corrupt file. The migration
  /// refuses to delete the txt on false, because with no .bak there is no undo.
  /// `seenSerial` collects every serial number the file NAMED, so the caller can prove the json
  /// it is about to write can actually represent what the txt held (see LoadSetting's migration).
  bool ApplyLegacyTxtSettings(QFile & file, QList<int> * seenSerial = nullptr);

  void SetMaxFillTime(unsigned short milliSec) { maxFillTimeinMilliSec = milliSec;}
  unsigned short GetMaxFillTime() const {return maxFillTimeinMilliSec;};

  QVector<int> generateNonRepeatedCombination(int size);

  void ReplotHistograms();

signals:
  // void startWorkerTimer(int interval);
  // void stopWorkerTimer();

public slots:
  void FillHistograms();
  /// MOVED OUT OF LINE for P22: the bodies now call RateMonitor methods, and this header only
  /// forward-declares it (RateMonitor.h includes THIS header, so including it back would be a
  /// cycle). master keeps these two out of line for the same reason.
  void startTimer();
  void stopTimer();

private:

  DigiManager * digiManager;
  unsigned int nDigi;

  long lastFilledIndex[MaxNumberOfDigitizer][MaxNumberOfChannel]; // ring-buffer fill index per channel

  /// Which plots are mounted in a pane. Written by UpdateVisibilityFlags() on the GUI thread and
  /// read by the fill worker, hence atomic. They gate the fill: only what is on screen is drained.
  std::atomic<bool> histVisibility[MaxNumberOfDigitizer][MaxNumberOfChannel];
  std::atomic<bool> hist2DVisibility[MaxNumberOfDigitizer];

  std::atomic<bool> isFillingHistograms;
  std::atomic<bool> suspendFilling;  // set while the GUI thread re-parents plot widgets

  /// Mirrors of GUI state the worker used to read straight off the widgets. QWidget accessors are
  /// not safe to call from another thread, so the GUI writes these and the worker reads them.
  std::atomic<bool> fillEnabled;     // mirrors chkIsFillHistogram
  std::atomic<bool> windowVisible;   // mirrors isVisible(), via show/hideEvent

  Histogram1D * hist[MaxNumberOfDigitizer][MaxNumberOfChannel];
  Histogram2D * hist2D[MaxNumberOfDigitizer];

  //^==================================================================== counters
  //^ The worker only ever increments these; the GUI alone touches the widgets, publishing through
  //^ Histogram1D::SetBinContents / Histogram2D::SetCellContents. Fill() mutates QCPItemText and
  //^ the colormap array, which the GUI thread is concurrently drawing -- see the notes on those
  //^ two methods. Same split QtHistRegistry (Analyzer.h) already uses for the online analyzer.
  struct H1Counts {
    int    nBin = 0;
    double lo = 0, hi = 0, dx = 1;
    int    nSeries = 1;                                   ///< 2 under PSD: long gate + short gate
    std::unique_ptr<std::atomic<uint32_t>[]> c[2];
    std::atomic<uint64_t> total{0}, under{0}, over{0};
  };
  struct H2Counts {
    Histogram2D::CellGeom g;   ///< the widget's real cell grid; never the requested bin count
    std::unique_ptr<std::atomic<uint32_t>[]> c;
    std::atomic<uint64_t> total{0}, out{0};
  };
  H1Counts c1[MaxNumberOfDigitizer][MaxNumberOfChannel];
  H2Counts c2[MaxNumberOfDigitizer];
  std::vector<uint32_t> scratch;   ///< GUI thread only

  /// rateStore and SampleRates() moved to the PUBLIC block above (P22: RateMonitor uses both).
  /// scratch for Rate()'s out-param. Member, not local: SampleRates() runs every fill tick and
  /// the value never escapes the call, so there is no reason to construct one per gate per tick.
  /// NOT shared with the worker -- SampleRates() is GUI thread only.
  double rateTmp = 0.;
  int rateBaseMs = 1000;
  /// monotonic ms clock for sampling (GUI thread, started in the ctor, restarted at run start)
  QElapsedTimer sampleClock;
  /// channels watched by something outside the pane grid (the RateMonitor window). Written on the
  /// GUI thread, read by the fill worker -- atomic for the same reason histVisibility is.
  std::atomic<bool> monitorSelected[MaxNumberOfDigitizer][MaxNumberOfChannel];

  void ResizeCounts1D(int d, int ch);   ///< (re)size from the widget's binning and zero
  void ResizeCounts2D(int d);
  void ClearAllCounts();
  void PublishHist1D(int d, int ch);    ///< counts -> widget. GUI thread.
  void PublishHist2D(int d);
  void AddCount1D(int d, int ch, int series, double v);   ///< worker thread
  void AddCount2D(int d, int ch, double e);

  QCheckBox * chkIsFillHistogram;

  QGroupBox * histBox;
  QGridLayout * histLayout;

  //^---- the split grid
  HistPane pane[MaxNumberOfPane];
  RComboBox * cbSplit;
  int splitRows, splitCols;

  void BuildPanes();
  void RebuildChannelCombo(int p);
  void ApplySplit(int rows, int cols, bool autoAssign = true);
  void SetPaneSource(int p, int digiID, int chID); // caller must fence with suspendFilling
  void PaneSelectionChanged(int p);                // fenced wrapper used by the pane combos
  void RefreshComboEnables();
  void UpdateVisibilityFlags();
  void UpdateRefreshRate();
  void WaitForFillToDrain();

  /// Connected to Histogram1D/Histogram2D AboutToRebin/ReBinned. The right-click Rebin frees and
  /// reallocates the very buffers the fill worker writes into, so the worker has to be drained
  /// across the whole operation -- the same suspendFilling fence SetPaneSource() uses.
  void BeginHistogramEdit();
  void EndHistogramEdit();

  int  NumberOfPanes() const { return splitRows * splitCols; }

  //^---- replot throttle
  QCheckBox * chkAutoRefresh;
  RSpinBox  * sbRefresh;
  QLabel    * lbEffRefresh;
  int replotDivider;
  int replotCounter;

  QString settingPath;
  /// the pre-json file, read ONCE by the migration and then removed (not renamed -- see above)
  QString legacySettingPath;

  /// ------------------------------------------------------------ auto save (P21)
  /// Debounce: markSettingsDirty() records when the last change happened; autoSaveTick() is a
  /// 250 ms poll that writes once the edits go quiet for sbAutoSaveQuietMs, with a
  /// max(5 s, 2x quiet) cap so endless editing still lands on disk.
  QCheckBox * chkAutoSave = nullptr;
  RSpinBox  * sbAutoSaveQuietMs = nullptr;
  QTimer    * autoSaveTimer = nullptr;
  bool settingsDirty = false;
  /// true only while LoadSetting() is applying the file it just read -- those applications are
  /// themselves markSettingsDirty() sources, and opening the app must not rewrite its own file.
  bool settingsLoading = false;
  QElapsedTimer dirtyClock;
  qint64 dirtyFirstMs = 0;
  qint64 dirtyMarkMs  = 0;
  /// one writer at a time; a second request COALESCES to the newest payload rather than racing
  std::atomic<bool> fileWriterBusy{false};
  bool filePending = false;
  QByteArray filePendingData;

  unsigned short maxFillTimeinMilliSec;

  bool isSignalSlotActive;

  QThread * workerThread;
  HistWorker * histWorker;
  RComboBox * cbRateBase = nullptr;   ///< the ONE rate window, see SetRateTimeBase()
  /// Created on the first Rate Monitor click, then only raised. Owned and deleted HERE --
  /// RateMonitor keeps a raw `ss` back-pointer, so it must die before this object does.
  RateMonitor * rateMonitor = nullptr;
  InfluxDB * influx = nullptr;        ///< NOT owned (MainWindow's singleton; may be null)
  QString influxDatabase;
  /// The monitor's "Influx out" preference, kept HERE rather than in the window: the window is
  /// created lazily and can be closed and reopened, and the setting must outlive it. Persisted as
  /// the json key "influxOut" (P21, 4b3bd7e) -- it was session-only until the json tranche landed.
  bool influxOut = false;
  /// mirrors startTimer/stopTimer so a monitor created MID-RUN knows to join the clock. GUI thread.
  bool acqRunning = false;
  QTimer * timer;
  /// GUI-thread clock for rate sampling. Deliberately SEPARATE from both other clocks:
  ///   * not on `timer` -- that drives the fill WORKER (histWorker was moveToThread'd), and
  ///     SampleRates() touches RateStore (QVector, not thread-safe) and SetDisplayRate() (a
  ///     QWidget). That is the same worker-thread QString race the adopted widgets were patched
  ///     for once already (update_from_master.md 9k).
  ///   * not from ReplotHistograms() -- master samples on its replot tick and CAN, because its
  ///     replot period is a timer. Ours is throttled by replotDivider inside a workDone handler,
  ///     so a user picking a 5 s refresh would sample every 5 s and a 1 s rate window would never
  ///     get its second point: the label would silently stop showing a rate. Sampling must not
  ///     ride the repaint cadence.
  /// Started and stopped with the fill timer, so no sampling happens while nothing is filling.
  QTimer * sampleTimer;

protected:
  /// Keep windowVisible in step without the worker having to call isVisible() itself.
  void showEvent(QShowEvent * event) override;
  void hideEvent(QHideEvent * event) override;
  /// master's: closing the histogram window closes its monitor, so the two cannot diverge into a
  /// hidden window still sampling. (hideEvent already stopped the timers -- this is the window
  /// itself going away.)
  void closeEvent(QCloseEvent * event) override;

};

// //^#======================================================== HistWorker
class HistWorker : public QObject{
  Q_OBJECT
public:
  HistWorker(SingleHistograms * parent): SS(parent){}

public slots:
  void FillHistograms(){
    SS->FillHistograms();
    emit workDone();
  }

signals:
  void workDone();

private:
  SingleHistograms * SS;
};

#endif
