#include "SingleHistograms.h"
#include "RateMonitor.h"      // P22
#include "ClassInfluxDB.h"   // P22: SetInflux forwards MainWindow's singleton

#include <algorithm>   // std::min in SampleRates()
#include <QValueAxis>
#include <QElapsedTimer>
#include <QGroupBox>
#include <QStandardItemModel>
#include <QLabel>
#include <QHBoxLayout>
#include <QRandomGenerator>
#include <QScreen>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <cstdio>      // ::rename() in writeSettingsFile

SingleHistograms::SingleHistograms(DigiManager * digiManager, unsigned int nDigi, QString rawDataPath, QMainWindow * parent) : QMainWindow(parent){
  DebugPrint("%s", "SingleHistograms");
  this->digiManager = digiManager;
  this->nDigi = nDigi;
  this->settingPath       = rawDataPath + "/HistogramSettings.json";
  this->legacySettingPath = rawDataPath + "/HistogramSettings.txt";

  maxFillTimeinMilliSec = SingleHistogramFillingTime;

  isSignalSlotActive = true;

  // ApplySplit() sets these; splitRows < 1 after LoadSetting() means "no saved layout"
  splitRows = 0;
  splitCols = 0;
  replotDivider = 1;
  replotCounter = 0;
  suspendFilling = false;
  windowVisible = false;   // showEvent() flips it; the window is not up yet
  fillEnabled   = false;

  setWindowTitle("Single Histograms");

  //====== resize window if screen too small
  QScreen * screen = QGuiApplication::primaryScreen();
  QRect screenGeo = screen->geometry();
  if( screenGeo.width() < 1000 || screenGeo.height() < 800) {
    setGeometry(0, 0, screenGeo.width() - 100, screenGeo.height() - 100);
  }else{
    setGeometry(0, 0, 1000, 800);
  }

  QWidget * layoutWidget = new QWidget(this);
  setCentralWidget(layoutWidget);
  QVBoxLayout * layout = new QVBoxLayout(layoutWidget);
  layoutWidget->setLayout(layout);

  {//^========================
    QGroupBox * controlBox = new QGroupBox("Control", this);
    layout->addWidget(controlBox);
    QGridLayout * ctrlLayout = new QGridLayout(controlBox);
    controlBox->setLayout(ctrlLayout);

    ctrlLayout->addWidget(new QLabel("Split :", this), 0, 0);

    cbSplit = new RComboBox(this);
    cbSplit->addItem("1 x 1",  1*100 +  1);
    cbSplit->addItem("1 x 2",  1*100 +  2);
    cbSplit->addItem("2 x 2",  2*100 +  2);
    cbSplit->addItem("2 x 3",  2*100 +  3);
    cbSplit->addItem("3 x 3",  3*100 +  3);
    cbSplit->addItem("4 x 4",  4*100 +  4);
    ctrlLayout->addWidget(cbSplit, 0, 1);
    connect( cbSplit, &RComboBox::currentIndexChanged, this, [=](int index){
      if( !isSignalSlotActive ) return;
      int code = cbSplit->itemData(index).toInt();
      ApplySplit(code / 100, code % 100);
    });

    QPushButton * bnClearHist = new QPushButton("Clear All Hist.", this);
    ctrlLayout->addWidget(bnClearHist, 0, 2, 1, 2);
    connect(bnClearHist, &QPushButton::clicked, this, [=](){
      /// Counters first: the widgets are only a view of them now, so clearing a widget without
      /// clearing its counters would be undone by the very next publish.
      ClearAllCounts();
      for( unsigned int i = 0; i < nDigi; i++){
        for( int j = 0; j < digiManager->GetNChannels(i); j++){
          if( hist[i][j] ) hist[i][j]->Clear();
        }
        if( hist2D[i] ) hist2D[i]->Clear();
      }
    });


    chkIsFillHistogram = new QCheckBox("Fill Histograms", this);
    ctrlLayout->addWidget(chkIsFillHistogram, 0, 4, 1, 2);
    chkIsFillHistogram->setChecked(false);
    isFillingHistograms = false;
    /// The worker cannot read checkState() itself -- QWidget accessors are GUI-thread only -- so
    /// mirror it. There was no connection here at all before; the worker just read the widget.
    fillEnabled = false;
    connect(chkIsFillHistogram, &QCheckBox::toggled, this, [=](bool on){
      /// Resuming must not replay the backlog. While the box was off the ADC thread kept pushing
      /// into the ring, so lastFilledIndex sat wherever the last sync left it -- potentially a
      /// whole run behind the live end. The first pass after enabling then drained up to a full
      /// RingBufferSize per channel in one burst: "check the box and the histogram suddenly
      /// fills a lot of data". Jump the cursor to the live end first, under the same fence the
      /// pane/rebin paths use. Counts are NOT cleared -- the plot keeps what it had.
      if( on ){
        suspendFilling = true;
        WaitForFillToDrain();
        ClearInternalDataCount();
        suspendFilling = false;
      }
      fillEnabled = on;
    });

    //^---- replot throttle : the fill timer stays at maxFillTimeinMilliSec,
    //^     only the number of replots per fill is reduced.
    chkAutoRefresh = new QCheckBox("Auto Refresh", this);
    chkAutoRefresh->setChecked(true);
    chkAutoRefresh->setToolTip("Pick the replot period from the number and type of displayed plots.");
    ctrlLayout->addWidget(chkAutoRefresh, 0, 6);
    connect(chkAutoRefresh, QCheckBoxStateSignal, this, [=](){
      if( !isSignalSlotActive ) return;
      UpdateRefreshRate();
      markSettingsDirty();
    });

    ctrlLayout->addWidget(new QLabel("Refresh [ms] :", this), 0, 7);

    sbRefresh = new RSpinBox(this, 0);
    sbRefresh->setRange(maxFillTimeinMilliSec, 5000);
    sbRefresh->setSingleStep(maxFillTimeinMilliSec);
    sbRefresh->setValue(maxFillTimeinMilliSec);
    sbRefresh->setEnabled(false); // Auto is on by default
    sbRefresh->SetToolTip();
    ctrlLayout->addWidget(sbRefresh, 0, 8);
    connect(sbRefresh, &RSpinBox::valueChanged, this, [=](double){
      if( !isSignalSlotActive ) return;
      UpdateRefreshRate();
      markSettingsDirty();
    });

    lbEffRefresh = new QLabel(this);
    lbEffRefresh->setStyleSheet("color:blue;");
    lbEffRefresh->setToolTip("Actual replot period. It is quantised to multiples of the fill period.");
    ctrlLayout->addWidget(lbEffRefresh, 0, 9, 1, 2);

    QLabel * lbSettingPath = new QLabel( settingPath , this);
    ctrlLayout->addWidget(lbSettingPath, 1, 0, 1, 9);

    QPushButton * bnSaveButton = new QPushButton("Save Hist. Settings", this);
    ctrlLayout->addWidget(bnSaveButton, 1, 9, 1, 2);
    connect(bnSaveButton, &QPushButton::clicked, this, &SingleHistograms::SaveSetting);

    //^---- Auto save (P21, master's b275b6f): every change schedules ONE debounced write
    //^     (quiet 1.5 s, starvation cap 5 s). Off = the button and the dtor's flush do
    //^     everything, like before this existed. Kept on row 1 next to the button rather than
    //^     master's row 3, because OUR control grid puts Save at (1,9) -- the two buttons that
    //^     share a footprint here are Save and Rate Monitor, not Save and Auto save.
    chkAutoSave = new QCheckBox("Auto save", this);
    chkAutoSave->setObjectName("chkAutoSave");
    chkAutoSave->setChecked(true);
    chkAutoSave->setToolTip("Write HistogramSettings.json 1.5 s after the last change "
      "(at most 5 s after the first). The write happens on its own "
      "thread -- the plots never wait for the disk. Uncheck to save "
      "only with the button.");
    connect(chkAutoSave, &QCheckBox::toggled, this, [=](bool on){
      if( !isSignalSlotActive ) return;
      sbAutoSaveQuietMs->setEnabled( on );
      if( on ){ markSettingsDirty(); return; }        // re-enabling: persist what changed meanwhile
      settingsDirty = false;                          // unchecking ABANDONS pending marks:
      if( autoSaveTimer ) autoSaveTimer->stop();      // manual mode means the button decides
    });

    //^ The quiet period itself: written this long after the LAST change; the starvation cap
    //^ rides along at max(5 s, 2 x quiet) -- see autoSaveTick.
    sbAutoSaveQuietMs = new RSpinBox(this);
    sbAutoSaveQuietMs->setObjectName("sbAutoSaveQuietMs");
    sbAutoSaveQuietMs->setRange(250, 60000);
    sbAutoSaveQuietMs->setDecimals(0);
    sbAutoSaveQuietMs->setSingleStep(250);
    sbAutoSaveQuietMs->setValue(1500);
    sbAutoSaveQuietMs->setSuffix(" ms");
    sbAutoSaveQuietMs->setToolTip("Auto save waits this long after the LAST change before writing "
      "(burst cap: max(5 s, 2x this). The write itself never blocks the plots.");
    connect(sbAutoSaveQuietMs, &RSpinBox::valueChanged, this, [=](double){
      if( !isSignalSlotActive ) return;
      markSettingsDirty();   // the wait time is itself a persisted preference
    });

    ctrlLayout->addWidget(chkAutoSave, 1, 3, 1, 2);
    ctrlLayout->addWidget(new QLabel("Wait time before Auto save :", this), 1, 4, 1, 2, Qt::AlignRight | Qt::AlignVCenter);
    ctrlLayout->addWidget(sbAutoSaveQuietMs, 1, 5);
    sbAutoSaveQuietMs->setEnabled(true);

    autoSaveTimer = new QTimer(this);
    autoSaveTimer->setObjectName("autoSaveTimer");
    connect(autoSaveTimer, &QTimer::timeout, this, &SingleHistograms::autoSaveTick);

    //^---- the trailing averaging window for EVERY instantaneous rate in the app: the histogram
    //^     "Total Entry [x.x Hz]" label and every gate label. One control, one value -- see
    //^     SetRateTimeBase(). Longer window = smoother (1/sqrt N), at the cost of lag.
    ctrlLayout->addWidget(new QLabel("Time average :", this), 2, 3);
    cbRateBase = new RComboBox(this);
    cbRateBase->setObjectName("cbRateBase");
    cbRateBase->blockSignals(true);   // seeded below; the slot must not fire during construction
    cbRateBase->addItem("1 s",   1000);
    cbRateBase->addItem("2 s",   2000);
    cbRateBase->addItem("5 s",   5000);
    cbRateBase->addItem("10 s",  10000);
    cbRateBase->addItem("30 s",  30000);
    cbRateBase->addItem("1 min", 60000);
    cbRateBase->addItem("5 min", 300000);
    cbRateBase->blockSignals(false);
    cbRateBase->setToolTip("Trailing averaging window for ALL instantaneous rates, shown as Hz: "
                           "histogram stat labels and gate labels. Longer = smoother (1/sqrt N).");
    ctrlLayout->addWidget(cbRateBase, 2, 4);
    QLabel * lbRateHint = new QLabel("(the rate shown is a sliding window)", this);
    lbRateHint->setStyleSheet("color:gray;");
    ctrlLayout->addWidget(lbRateHint, 2, 5, 1, 3);
    connect(cbRateBase, &RComboBox::currentIndexChanged, this, [=](int){
      if( !isSignalSlotActive ) return;
      SetRateTimeBase( cbRateBase->currentData().toInt() );
    });

    //^---- the companion rate window (P22). Created LAZILY on first click and only raised after
    //^     that, so a session that never opens it pays nothing: no second QCustomPlot, no timer.
    //^     Same row footprint as "Save Hist. Settings" so the two buttons align.
    QPushButton * bnRateMonitor = new QPushButton("Rate Monitor", this);
    bnRateMonitor->setObjectName("bnRateMonitor");
    ctrlLayout->addWidget(bnRateMonitor, 2, 0, 1, 2);
    connect(bnRateMonitor, &QPushButton::clicked, this, [=](){
      if( rateMonitor == nullptr ){
        rateMonitor = new RateMonitor(digiManager, nDigi, this);
        rateMonitor->SetInflux( influx, influxDatabase, influxOut );
        /// Created AFTER the run already started: join it now. Without this the window opens blank
        /// and stays blank until the next Start, because its DAQ gate is closed.
        if( acqRunning ) rateMonitor->DAQStarted();
      }
      rateMonitor->show();
      rateMonitor->raise();
      rateMonitor->activateWindow();
    });
    SetRateTimeBase(rateBaseMs);   /// seed the combo from the default so the two cannot disagree

  }

  {//^========================
    // null / false the full arrays: the pane code indexes them by combo position,
    // which is only bounded by MaxNumberOfDigitizer, not by nDigi.
    for( unsigned int i = 0; i < MaxNumberOfDigitizer; i++ ) {
      hist2D[i] = nullptr;
      hist2DVisibility[i] = false;
      for( int j = 0; j < MaxNumberOfChannel ; j++ ) {
        hist[i][j] = nullptr;
        histVisibility[i][j] = false;
      }
    }

    histBox = new QGroupBox("Histograms", this);
    layout->addWidget(histBox);
    histLayout = new QGridLayout(histBox);
    histBox->setLayout(histLayout);

    double eMax = 5000;
    double eMin = 0;
    double nBin = 200;

    for( unsigned int i = 0; i < nDigi; i++){
      for( int j = 0; j < digiManager->GetNChannels(i); j++){
        hist[i][j] = new Histogram1D("Digi-" + QString::number(digiManager->GetSerialNumber(i)) +", Ch-" +  QString::number(j), "Raw Energy [ch]", nBin, eMin, eMax);
        /// The channel's name in the RateStore. Carries the SERIAL NUMBER, not just the index: a
        /// key that is only "d0_ch5" cannot survive two different boards having been digitizer 0
        /// during one session (close, reopen a different unit), and the monitor would plot the
        /// previous board's history as a continuation. Same key master uses.
        hist[i][j]->SetRateKey( QString("d%1_sn%2_ch%3").arg(i)
                                 .arg(digiManager->GetSerialNumber(i)).arg(j) );
        if( digiManager->GetFPGAType(i) == DPPType::PSD ){
          hist[i][j]->AddDataList("Short Energy", Qt::green);
        }
        connect(hist[i][j], &Histogram1D::AboutToRebin, this, &SingleHistograms::BeginHistogramEdit);
        connect(hist[i][j], &Histogram1D::ReBinned,     this, &SingleHistograms::EndHistogramEdit);
        /// A deleted gate's rate history must go with it, or the next gate that happens to reuse
        /// the key inherits a stranger's history. GateId is never reused within a widget, so this
        /// is belt-and-braces against a rebin/recreate -- cheap either way.
        /// The gate signals announce EXISTENCE, which is what the monitor's picker lists. Step 17
        /// ported only GateDeleted (enough for a store that nothing else read); with the monitor in,
        /// a gate that is CREATED or RENAMED must also reach the store, or the picker cannot list a
        /// gate until the DAQ happens to sample it -- and Register() is what makes the key exist.
        /// master's set, verbatim, with digiManager for digi[].
        connect(hist[i][j], &Histogram1D::GateDeleted,  this, [this](const QString & k){
          rateStore.Drop(k);
          if( rateMonitor ) rateMonitor->RefreshStorePicker();
          markSettingsDirty();
        });
        connect(hist[i][j], &Histogram1D::GateCreated,  this, [=](const QString & k, const QString & name){
          rateStore.Register(k);
          rateStore.SetMeta(k, i, j, QString("Digi-%1 ch-%2  ·  %3").arg(digiManager->GetSerialNumber(i)).arg(j).arg(name));
          if( rateMonitor ) rateMonitor->RefreshStorePicker();
          markSettingsDirty();
        });
        connect(hist[i][j], &Histogram1D::GateRenamed,  this, [=](const QString & k, const QString & name){
          rateStore.SetMeta(k, i, j, QString("Digi-%1 ch-%2  ·  %3").arg(digiManager->GetSerialNumber(i)).arg(j).arg(name));
          if( rateMonitor ) rateMonitor->RefreshStorePicker();
          markSettingsDirty();
        });
        /// A gate DRAG is a layout change: the bounds are saved, so the file must be rewritten.
        /// The one master marks that step 17's rate port did not need -- it changed no file.
        connect(hist[i][j], &Histogram1D::GateBoundsChanged, this, [this](const QString &){ markSettingsDirty(); });
      }
      hist2D[i] = new Histogram2D("Digi-" + QString::number(digiManager->GetSerialNumber(i)), "Channel", "Raw Energy [ch]", digiManager->GetNChannels(i), 0, digiManager->GetNChannels(i), nBin, eMin, eMax);
      hist2D[i]->SetChannelMap(true, digiManager->GetNChannels(i) < 20  ? 1 : 4);
      hist2D[i]->Rebin(digiManager->GetNChannels(i), -0.5, digiManager->GetNChannels(i)+0.5, nBin, eMin, eMax);
      connect(hist2D[i], &Histogram2D::AboutToRebin, this, &SingleHistograms::BeginHistogramEdit);
      connect(hist2D[i], &Histogram2D::ReBinned,     this, &SingleHistograms::EndHistogramEdit);
    }

    BuildPanes();

    LoadSetting(); // may call ApplySplit() / SetPaneSource() from its PANEL section

    if( splitRows < 1 ){
      // no saved layout (first run, or a settings file from before the split grid)
      // : fall back to the old single 2D overview of digi-0
      ApplySplit(1, 1, false);
      suspendFilling = true;
      SetPaneSource(0, 0, digiManager->GetNChannels(0));
      suspendFilling = false;
    }else{
      // a saved layout, but none of its sources resolved - e.g. the digitizers were
      // swapped since. Do not leave the user with a grid of empty panes.
      bool anyShown = false;
      for( int p = 0; p < NumberOfPanes(); p++ ) if( pane[p].digiID >= 0 ){ anyShown = true; break; }
      if( !anyShown ) ApplySplit(splitRows, splitCols, true);
    }

    RefreshComboEnables();
    UpdateVisibilityFlags();
    UpdateRefreshRate();

    /// After LoadSetting(), because its Rebin() calls are what decide the final binning. The
    /// worker thread is not started until the end of this constructor, so no fence is needed.
    for( unsigned int i = 0; i < nDigi; i++ ){
      for( int ch = 0; ch < digiManager->GetNChannels(i); ch++ ) ResizeCounts1D(i, ch);
      ResizeCounts2D(i);
    }
  }

  layout->setStretch(0, 1);
  layout->setStretch(1, 6);

  /// The state on disk IS the state we just loaded: whatever marking the construction pass
  /// triggered (defaults, refresh widgets, the SetRateTimeBase seed below), the window must not
  /// dirty-save itself open. master's line, same position; ours additionally has to cover the
  /// P22 SetRateTimeBase(rateBaseMs) seed, which master's constructor does not do.
  settingsDirty = false;
  if( autoSaveTimer ) autoSaveTimer->stop();

  ClearInternalDataCount();


  workerThread = new QThread(this);
  histWorker = new HistWorker(this);
  timer = new QTimer(this);

  /// Rate sampling. Bounded by MaxNumberOf*, not nDigi: every other array here is fully sized and
  /// the pane code indexes by combo position, which is only bounded by the maxima.
  for( unsigned int i = 0; i < MaxNumberOfDigitizer; i++ )
    for( int j = 0; j < MaxNumberOfChannel; j++ ) monitorSelected[i][j] = false;

  sampleClock.start();     /// monotonic ms clock for the whole session (GUI thread)
  sampleTimer = new QTimer(this);
  sampleTimer->setTimerType(Qt::CoarseTimer);
  connect(sampleTimer, &QTimer::timeout, this, &SingleHistograms::SampleRates);

  histWorker->moveToThread(workerThread);

  // this is another way
  // timer = new QTimer();
  // timer->moveToThread(workerThread);
  // connect(this, &SingleHistograms::startWorkerTimer, timer, static_cast<void(QTimer::*)(int)>(&QTimer::start));
  // connect(this, &SingleHistograms::stopWorkerTimer, timer, &QTimer::stop);

  isFillingHistograms = false;
  connect(timer, &QTimer::timeout, histWorker, &HistWorker::FillHistograms);
  connect( histWorker, &HistWorker::workDone, this, &SingleHistograms::ReplotHistograms);

  workerThread->start();

}

SingleHistograms::~SingleHistograms(){
  DebugPrint("%s", "SingleHistograms");

  timer->stop();
  sampleTimer->stop();

  /// BEFORE anything else: RateMonitor holds a raw `ss` back-pointer and its own timer calls
  /// ss->SampleRates(). Deleting it last would leave a window that can tick into a half-dead
  /// owner -- and a QWidget with Qt::Window flags is not parented here, so it would not be
  /// cleaned up by the parent chain either.
  if( rateMonitor ){
    rateMonitor->close();
    delete rateMonitor;
    rateMonitor = nullptr;
  }

  if( workerThread->isRunning() ){
    workerThread->quit();
    workerThread->wait();
  }

  /// P21: the BLOCKING flush, not SaveSetting() -- the button's path is asynchronous by design
  /// (build here, write on a one-shot thread so NFS never hitches the plots), and a destructor
  /// must not return while a thread still holds `this`. flushSettingsBlocking() waits out any
  /// write in flight and then owns the file. Master does the same, for the same reason.
  flushSettingsBlocking();

  for( unsigned int i = 0; i < MaxNumberOfDigitizer; i++ ){
    for( int ch = 0; ch < MaxNumberOfChannel; ch++){
      delete hist[i][ch];
      hist[i][ch] = nullptr;
    }
    delete hist2D[i];
    hist2D[i] = nullptr;
  }
}

void SingleHistograms::ClearInternalDataCount(){
  DebugPrint("%s", "SingleHistograms");
  for( unsigned int i = 0; i < nDigi; i++){
    for( int ch = 0; ch < digiManager->GetNChannels(i) ; ch++) {
      lastFilledIndex[i][ch] = digiManager->GetRingBuffer(i, ch).index();
    }
  }
}

//^#======================================================== counters
//^ See the note on the H1Counts/H2Counts declarations: the worker touches only these, never a
//^ widget. Every function here except AddCount1D/AddCount2D is GUI thread only, and the resize
//^ ones additionally need the suspendFilling fence, because they reallocate under the worker.

void SingleHistograms::ResizeCounts1D(int d, int ch){
  if( d < 0 || d >= (int)MaxNumberOfDigitizer || ch < 0 || ch >= MaxNumberOfChannel ) return;
  Histogram1D * w = hist[d][ch];
  if( w == nullptr ) return;

  H1Counts & h = c1[d][ch];
  h.nBin    = w->GetNBin();
  h.lo      = w->GetXMin();
  h.hi      = w->GetXMax();
  h.dx      = ( h.nBin > 0 ) ? (h.hi - h.lo)/h.nBin : 1;
  h.nSeries = ( d < (int)nDigi && digiManager->GetFPGAType(d) == DPPType::PSD ) ? 2 : 1;

  for( int s = 0; s < 2; s++ ){
    if( s < h.nSeries && h.nBin > 0 ){
      h.c[s].reset(new std::atomic<uint32_t>[h.nBin]);
      for( int b = 0; b < h.nBin; b++ ) h.c[s][b].store(0, std::memory_order_relaxed);
    }else{
      h.c[s].reset();
    }
  }
  h.total.store(0); h.under.store(0); h.over.store(0);
}

void SingleHistograms::ResizeCounts2D(int d){
  if( d < 0 || d >= (int)MaxNumberOfDigitizer ) return;
  if( hist2D[d] == nullptr ) return;

  H2Counts & h = c2[d];
  h.g = hist2D[d]->GetCellGeom();
  const size_t n = (size_t)h.g.nx * h.g.ny;
  if( n > 0 ){
    h.c.reset(new std::atomic<uint32_t>[n]);
    for( size_t k = 0; k < n; k++ ) h.c[k].store(0, std::memory_order_relaxed);
  }else{
    h.c.reset();
  }
  h.total.store(0); h.out.store(0);
}

void SingleHistograms::ClearAllCounts(){
  for( unsigned int i = 0; i < MaxNumberOfDigitizer; i++ ){
    for( int ch = 0; ch < MaxNumberOfChannel; ch++ ){
      H1Counts & h = c1[i][ch];
      for( int s = 0; s < 2; s++ ){
        if( !h.c[s] ) continue;
        for( int b = 0; b < h.nBin; b++ ) h.c[s][b].store(0, std::memory_order_relaxed);
      }
      h.total.store(0); h.under.store(0); h.over.store(0);
    }
    H2Counts & g = c2[i];
    if( g.c ){
      const size_t n = (size_t)g.g.nx * g.g.ny;
      for( size_t k = 0; k < n; k++ ) g.c[k].store(0, std::memory_order_relaxed);
    }
    g.total.store(0); g.out.store(0);
  }
}

void SingleHistograms::AddCount1D(int d, int ch, int series, double v){
  H1Counts & h = c1[d][ch];
  if( series >= h.nSeries || !h.c[series] ) return;

  /// Series 0 owns the total/under/over counters, exactly as Histogram1D::Fill() does for ID 0,
  /// so the stat labels keep reading the same as before the port.
  if( series == 0 ){
    h.total.fetch_add(1, std::memory_order_relaxed);
    if( v <  h.lo ){ h.under.fetch_add(1, std::memory_order_relaxed); return; }
    if( v >= h.hi ){ h.over .fetch_add(1, std::memory_order_relaxed); return; }
  }else{
    if( v < h.lo || v >= h.hi ) return;
  }

  const int b = (int)((v - h.lo)/h.dx);
  if( b >= 0 && b < h.nBin ) h.c[series][b].fetch_add(1, std::memory_order_relaxed);
}

void SingleHistograms::AddCount2D(int d, int ch, double e){
  H2Counts & h = c2[d];
  if( !h.c ) return;
  h.total.fetch_add(1, std::memory_order_relaxed);
  int ix = 0, iy = 0;
  if( !Histogram2D::CoordToCell(h.g, (double)ch, e, &ix, &iy) ){
    h.out.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  h.c[(size_t)ix * h.g.ny + iy].fetch_add(1, std::memory_order_relaxed);
}

void SingleHistograms::PublishHist1D(int d, int ch){
  if( hist[d][ch] == nullptr ) return;
  H1Counts & h = c1[d][ch];
  if( h.nBin <= 0 ) return;

  scratch.resize(h.nBin);
  const unsigned long tot = (unsigned long) h.total.load(std::memory_order_relaxed);
  const unsigned long un  = (unsigned long) h.under.load(std::memory_order_relaxed);
  const unsigned long ov  = (unsigned long) h.over .load(std::memory_order_relaxed);

  /// Ascending series order matters: SetBinContents only resets yMax on series 0 and grows it
  /// from there, so the axis ends up covering both the long and the short gate.
  for( int s = 0; s < h.nSeries; s++ ){
    if( !h.c[s] ) continue;
    for( int b = 0; b < h.nBin; b++ ) scratch[b] = h.c[s][b].load(std::memory_order_relaxed);
    hist[d][ch]->SetBinContents(scratch.data(), h.nBin, tot, un, ov, s);
  }
}

void SingleHistograms::PublishHist2D(int d){
  if( hist2D[d] == nullptr ) return;
  H2Counts & h = c2[d];
  if( !h.c ) return;

  const size_t n = (size_t)h.g.nx * h.g.ny;
  scratch.resize(n);
  for( size_t k = 0; k < n; k++ ) scratch[k] = h.c[k].load(std::memory_order_relaxed);

  /// Histogram2D::Fill() counted only in-plot hits into the centre box, so subtract the rejects
  /// to keep that number meaning what it has always meant here.
  const unsigned long tot = (unsigned long) h.total.load(std::memory_order_relaxed);
  const unsigned long out = (unsigned long) h.out.load(std::memory_order_relaxed);
  hist2D[d]->SetCellContents(scratch.data(), h.g.nx, h.g.ny, tot > out ? tot - out : 0, 0, out);
}

//^#======================================================== the split grid

void SingleHistograms::BuildPanes(){
  DebugPrint("%s", "SingleHistograms");

  QFont smallFont = font();
  smallFont.setPointSize( qMax(7, smallFont.pointSize() - 1) );

  for( int p = 0; p < MaxNumberOfPane; p++ ){

    pane[p].digiID      = -1;
    pane[p].chID        = -1;
    pane[p].savedDigiID = -1;
    pane[p].savedChID   = -1;

    pane[p].box = new QWidget(histBox);
    pane[p].box->hide();

    pane[p].boxLayout = new QVBoxLayout(pane[p].box);
    pane[p].boxLayout->setContentsMargins(0, 0, 0, 0);
    pane[p].boxLayout->setSpacing(2);

    //---- header : the two source combos
    QWidget * header = new QWidget(pane[p].box);
    QHBoxLayout * headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(0, 0, 0, 0);
    headerLayout->setSpacing(2);

    pane[p].cbDigi = new RComboBox(header);
    pane[p].cbDigi->setFont(smallFont);
    // do not let a long serial number force the whole 4x4 grid wide
    pane[p].cbDigi->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    pane[p].cbDigi->setMinimumContentsLength(7);
    pane[p].cbDigi->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    for( unsigned int i = 0; i < nDigi; i++) pane[p].cbDigi->addItem("Digi-" + QString::number( digiManager->GetSerialNumber(i) ), i);
    headerLayout->addWidget(pane[p].cbDigi);

    pane[p].cbCh = new RComboBox(header);
    pane[p].cbCh->setFont(smallFont);
    pane[p].cbCh->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    pane[p].cbCh->setMinimumContentsLength(6);
    pane[p].cbCh->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    headerLayout->addWidget(pane[p].cbCh);

    pane[p].boxLayout->addWidget(header); // layout index 0

    //---- placeholder, occupies layout index 1 while the pane has no source
    pane[p].placeholder = new QLabel("- empty -", pane[p].box);
    pane[p].placeholder->setAlignment(Qt::AlignCenter);
    pane[p].placeholder->setStyleSheet("color:gray; border: 1px dashed gray;");
    pane[p].boxLayout->addWidget(pane[p].placeholder, 1);

    RebuildChannelCombo(p);

    connect( pane[p].cbDigi, &RComboBox::currentIndexChanged, this, [=](int){
      if( !isSignalSlotActive ) return;
      RebuildChannelCombo(p); // channel count differs between digitizers
      PaneSelectionChanged(p);
    });

    connect( pane[p].cbCh, &RComboBox::currentIndexChanged, this, [=](int){
      if( !isSignalSlotActive ) return;
      PaneSelectionChanged(p);
    });
  }
}

void SingleHistograms::RebuildChannelCombo(int p){
  if( p < 0 || p >= MaxNumberOfPane ) return;

  bool oldFlag = isSignalSlotActive;
  isSignalSlotActive = false;

  int d = pane[p].cbDigi->currentIndex();
  int wantCh = pane[p].cbCh->count() > 0 ? pane[p].cbCh->currentData().toInt() : -1;

  pane[p].cbCh->clear();
  pane[p].cbCh->addItem("None", -1);
  if( d >= 0 && d < (int)nDigi ){
    int nCh = digiManager->GetNChannels(d);
    pane[p].cbCh->addItem("All Ch", nCh); // the 2D overview of this digitizer
    for( int i = 0; i < nCh; i++) pane[p].cbCh->addItem("ch-" + QString::number(i), i);
  }

  int index = pane[p].cbCh->findData(wantCh);
  pane[p].cbCh->setCurrentIndex( index >= 0 ? index : 0 );

  isSignalSlotActive = oldFlag;
}

void SingleHistograms::WaitForFillToDrain(){
  // suspendFilling must already be set; FillHistograms() then backs off at its next entry,
  // and also at its next channel -- see the loop conditions there.
  int guard = 0;
  while( isFillingHistograms && guard++ < 200 ) QThread::msleep(1);
}

void SingleHistograms::BeginHistogramEdit(){
  suspendFilling = true;
  WaitForFillToDrain();
}

void SingleHistograms::EndHistogramEdit(){

  /// Re-sync the counters to the binning the widget has just moved to, before letting the worker
  /// back in. sender() identifies which plot rebinned -- the counters are per histogram, and one
  /// left on the old binning would be published against the new axis.
  QObject * s = sender();
  bool done = false;
  for( unsigned int i = 0; i < nDigi && !done; i++ ){
    if( s == hist2D[i] ){ ResizeCounts2D(i); break; }
    for( int ch = 0; ch < digiManager->GetNChannels(i); ch++ ){
      if( s == hist[i][ch] ){ ResizeCounts1D(i, ch); done = true; break; }
    }
  }

  suspendFilling = false;

  /// P21: the geometry a rebin just moved IS what the settings file stores, so the save has to
  /// follow. Emitted from LoadSetting's own Rebins too -- those are dropped by settingsLoading.
  markSettingsDirty();
}

void SingleHistograms::SetPaneSource(int p, int d, int ch){
  if( p < 0 || p >= MaxNumberOfPane ) return;

  //---- normalise the request
  if( d < 0 || d >= (int)nDigi ){
    d  = -1;
    ch = -1;
  }else{
    int nCh = digiManager->GetNChannels(d);
    if( ch < 0 || ch > nCh ) ch = -1;   // ch == nCh is the 2D overview
    if( ch < 0 ) d = -1;
  }

  //---- a Histogram1D/2D is the widget that owns its data, so it can only live in
  //---- one pane. The combos grey out taken sources, this guards the other callers.
  if( d >= 0 ){
    for( int q = 0; q < MaxNumberOfPane; q++ ){
      if( q == p ) continue;
      if( pane[q].digiID == d && pane[q].chID == ch ){
        d  = -1;
        ch = -1;
        break;
      }
    }
  }

  //---- unmount whatever sits at layout index 1 (a plot, or the placeholder)
  QLayoutItem * item = pane[p].boxLayout->takeAt(1);
  if( item ){
    QWidget * w = item->widget();
    if( w ){
      // stay a (hidden, un-laid-out) child of this box so it keeps an owner;
      // mounting it elsewhere re-parents it again
      w->setParent(pane[p].box);
      w->hide();
    }
    delete item; // the layout item, not the widget
  }

  //---- mount the new one
  QWidget * newWidget = nullptr;
  if( d >= 0 ){
    newWidget = ( ch == digiManager->GetNChannels(d) ) ? static_cast<QWidget*>(hist2D[d])
                                                  : static_cast<QWidget*>(hist[d][ch]);
  }
  if( newWidget == nullptr ){
    newWidget = pane[p].placeholder;
    d  = -1;
    ch = -1;
  }

  newWidget->setParent(pane[p].box);
  pane[p].boxLayout->insertWidget(1, newWidget, 1);
  newWidget->show();

  pane[p].digiID = d;
  pane[p].chID   = ch;
  if( d >= 0 ){
    pane[p].savedDigiID = d;
    pane[p].savedChID   = ch;
  }

  //---- reflect the result back into the combos (also shows a refused request)
  bool oldFlag = isSignalSlotActive;
  isSignalSlotActive = false;
  if( d >= 0 && pane[p].cbDigi->currentIndex() != d ){
    pane[p].cbDigi->setCurrentIndex(d);
    RebuildChannelCombo(p);
  }
  int index = pane[p].cbCh->findData(ch);
  pane[p].cbCh->setCurrentIndex( index >= 0 ? index : 0 );
  isSignalSlotActive = oldFlag;

  /// Here, at the single choke point for "what a pane shows", rather than only in the three
  /// callers that happen to do it today. These flags now gate the fill, so a caller that forgot
  /// would silently stop a channel accumulating -- a much worse failure than a redundant refresh.
  UpdateVisibilityFlags();
  markSettingsDirty();   /// P21: pane sources are part of the saved layout
}

void SingleHistograms::PaneSelectionChanged(int p){
  suspendFilling = true;
  WaitForFillToDrain();

  SetPaneSource(p, pane[p].cbDigi->currentIndex(), pane[p].cbCh->currentData().toInt());

  suspendFilling = false;

  RefreshComboEnables();
  UpdateVisibilityFlags();
  UpdateRefreshRate();
}

void SingleHistograms::ApplySplit(int rows, int cols, bool autoAssign){
  DebugPrint("%s", "SingleHistograms");

  // clamp : cbSplit only offers sane values, a hand-edited settings file may not
  rows = qBound(1, rows, 4);
  cols = qBound(1, cols, 4);

  int nPane = rows * cols;

  suspendFilling = true;
  WaitForFillToDrain();

  //---- panes that go out of view release their source, so the channels they held
  //---- become selectable again. The selection itself is remembered in savedDigiID.
  for( int p = nPane; p < MaxNumberOfPane; p++ ) SetPaneSource(p, -1, -1);

  //---- rebuild the grid
  for( int p = 0; p < MaxNumberOfPane; p++ ){
    histLayout->removeWidget(pane[p].box);
    pane[p].box->hide();
  }
  for( int i = 0; i < 4; i++ ){
    histLayout->setRowStretch(i, 0);
    histLayout->setColumnStretch(i, 0);
  }
  for( int p = 0; p < nPane; p++ ){
    histLayout->addWidget(pane[p].box, p / cols, p % cols);
    pane[p].box->show();
  }
  for( int r = 0; r < rows; r++ ) histLayout->setRowStretch(r, 1);
  for( int c = 0; c < cols; c++ ) histLayout->setColumnStretch(c, 1);

  splitRows = rows;
  splitCols = cols;

  //---- give newly visible panes something to show
  if( autoAssign ){
    for( int p = 0; p < nPane; p++ ){
      if( pane[p].digiID >= 0 ) continue;

      int d  = pane[p].savedDigiID;
      int ch = pane[p].savedChID;

      SetPaneSource(p, d, ch);           // restores the remembered pick if still free
      if( pane[p].digiID >= 0 ) continue;

      // otherwise take the first unclaimed channel
      bool found = false;
      for( unsigned int i = 0; i < nDigi && !found; i++){
        for( int j = 0; j < digiManager->GetNChannels(i) && !found; j++){
          bool taken = false;
          for( int q = 0; q < MaxNumberOfPane && !taken; q++ ){
            if( q == p ) continue;
            if( pane[q].digiID == (int)i && pane[q].chID == j ) taken = true;
          }
          if( taken ) continue;
          SetPaneSource(p, i, j);
          found = true;
        }
      }
    }
  }

  suspendFilling = false;

  //---- keep cbSplit in step when the split came from a file rather than the combo
  bool oldFlag = isSignalSlotActive;
  isSignalSlotActive = false;
  int index = cbSplit->findData(rows * 100 + cols);
  if( index >= 0 ) cbSplit->setCurrentIndex(index);
  isSignalSlotActive = oldFlag;

  RefreshComboEnables();
  UpdateVisibilityFlags();
  UpdateRefreshRate();
}

void SingleHistograms::RefreshComboEnables(){
  // same idea as Scope::ProbeChange() : grey out what another pane already shows
  int nPane = NumberOfPanes();

  for( int p = 0; p < nPane; p++ ){
    QStandardItemModel * model = qobject_cast<QStandardItemModel*>(pane[p].cbCh->model());
    if( model == nullptr ) continue;

    int d = pane[p].cbDigi->currentIndex();

    for( int r = 0; r < pane[p].cbCh->count(); r++){
      int chData = pane[p].cbCh->itemData(r).toInt();

      bool taken = false;
      if( chData >= 0 && d >= 0 ){ // the "None" row is always selectable
        for( int q = 0; q < nPane && !taken; q++ ){
          if( q == p ) continue;
          if( pane[q].digiID == d && pane[q].chID == chData ) taken = true;
        }
      }
      model->item(r)->setEnabled(!taken);
    }
  }
}

void SingleHistograms::UpdateVisibilityFlags(){
  for( unsigned int i = 0; i < MaxNumberOfDigitizer; i++){
    hist2DVisibility[i] = false;
    for( int j = 0; j < MaxNumberOfChannel; j++) histVisibility[i][j] = false;
  }

  int nPane = NumberOfPanes();
  for( int p = 0; p < nPane; p++ ){
    int d  = pane[p].digiID;
    int ch = pane[p].chID;
    if( d < 0 || ch < 0 ) continue;
    if( ch == digiManager->GetNChannels(d) ){
      hist2DVisibility[d] = true;
    }else{
      histVisibility[d][ch] = true;
    }
  }
}

void SingleHistograms::UpdateRefreshRate(){
  int nPane = NumberOfPanes();

  int n1D = 0, n2D = 0;
  for( int p = 0; p < nPane; p++ ){
    int d  = pane[p].digiID;
    int ch = pane[p].chID;
    if( d < 0 || ch < 0 ) continue;
    if( ch == digiManager->GetNChannels(d) ) n2D++; else n1D++;
  }

  int cost = n1D + 2*n2D; // a colormap costs about twice a 1D graph to redraw
  int autoMs = maxFillTimeinMilliSec * qMax(1, (cost + 1)/2);

  bool isAuto = chkAutoRefresh->isChecked();
  int targetMs = isAuto ? autoMs : (int)sbRefresh->value();

  replotDivider = qMax(1, (int)qRound((double)targetMs / maxFillTimeinMilliSec));
  replotCounter = 0;

  bool oldFlag = isSignalSlotActive;
  isSignalSlotActive = false;
  sbRefresh->setEnabled(!isAuto);
  if( isAuto ) sbRefresh->setValue(autoMs);
  isSignalSlotActive = oldFlag;

  int effMs = replotDivider * maxFillTimeinMilliSec;
  lbEffRefresh->setText( QString("Replot: %1 ms (%2 plot%3)").arg(effMs).arg(n1D + n2D).arg(n1D + n2D == 1 ? "" : "s") );
}

void SingleHistograms::FillHistograms(){

  /// Atomic mirrors, not isVisible() and checkState(): this runs on the worker thread and QWidget
  /// accessors are not safe to call from one. The GUI writes them, see showEvent/hideEvent and
  /// the chkIsFillHistogram connection.
  if( !windowVisible ) return;
  if( !fillEnabled ) return;
  if( suspendFilling ) return;

  // Claim the fill, then re-check: the GUI thread sets suspendFilling and only then
  // waits for isFillingHistograms to clear, so with both seq_cst one of the two sees
  // the other and we never fill into a plot that is being re-parented.
  bool expected = false;
  if( !isFillingHistograms.compare_exchange_strong(expected, true) ) return;
  if( suspendFilling ){
    isFillingHistograms = false;
    return;
  }
  // printf("####################### SingleHistograms::%s\n", __func__);
  // qDebug() << __func__ << "| thread:" << QThread::currentThreadId();

  long totalFilled = 0;
  bool timeout = false;

  /// One pass is budgeted. Without this a single pass can drain 20 boards x 64 channels x a full
  /// ring while the timer keeps queueing the next one into this thread's event loop.
  QElapsedTimer budget;
  budget.start();

  /// suspendFilling is re-tested per channel, not only at entry. WaitForFillToDrain() gives up
  /// after 200 ms, and one pass can take far longer than that at rate -- so without this the GUI
  /// thread would sail past the fence and rebin under a live fill. Both loops fall through to the
  /// isFillingHistograms reset below, which is what the waiter is actually watching.
  for( int ID = 0; ID < (int)nDigi && !timeout && !suspendFilling; ID++){
    bool isPSD = digiManager->GetFPGAType(ID) == DPPType::PSD;
    for( int ch = 0; ch < digiManager->GetNChannels(ID) && !timeout && !suspendFilling; ch++){

      /// Only what is on screen. The 2D term is not redundant: hist2D[ID] is fed by every channel
      /// of the board, so a channel still has to be drained when its board's overview is mounted
      /// even though its own 1D plot is not.
      ///
      /// lastFilledIndex is deliberately left behind for a skipped channel. That is what makes the
      /// lap check below jump straight to recent data when the plot comes back, so a newly shown
      /// pane starts with up to a ring of history rather than empty.
      /// "mounted OR monitored", and the second half arrived with P22. Step 17 ported only the
      /// first two terms -- harmless then, since nothing could set monitorSelected -- and the
      /// monitor is what makes the third load-bearing: SetMonitorSelected() exists precisely so a
      /// traced channel that is NOT in a pane still drains, and without this clause the counters
      /// stay empty and its trace is a flat line.
      ///
      /// The flat line is only VISIBLE when no 2D overview is mounted: hist2DVisibility[ID] covers
      /// every channel of a board whose overview is on screen, so with a pane set to "All Ch" the
      /// middle term already fills everything and this clause is never the reason. That ordering is
      /// why the test unmounts the overview first -- see the comment on UnmountOverview() in
      /// tests/check_rate_monitor.cpp, and note that a first version of that test left the overview
      /// mounted and PASSED WITH THIS CLAUSE DELETED.
      if( !histVisibility[ID][ch].load(std::memory_order_relaxed) &&
          !hist2DVisibility[ID].load(std::memory_order_relaxed) &&
          !monitorSelected[ID][ch].load(std::memory_order_relaxed) ) continue;

      long absIndex = digiManager->GetRingBuffer(ID, ch).index();
      long gap = absIndex - lastFilledIndex[ID][ch];

      if( gap <= 0 ) continue;

      // if gap is bigger than ring buffer, skip the old data
      if( gap > (long)digiManager->GetRingBuffer(ID, ch).size() ) {
        lastFilledIndex[ID][ch] = absIndex - digiManager->GetRingBuffer(ID, ch).size();
        gap = digiManager->GetRingBuffer(ID, ch).size();
      }

      long filled = 0;
      while( lastFilledIndex[ID][ch] < absIndex ){
        HitSummary hs = digiManager->GetRingBuffer(ID, ch).at(lastFilledIndex[ID][ch]);
        lastFilledIndex[ID][ch] ++;

        AddCount1D(ID, ch, 0, hs.energy);
        if( isPSD ) AddCount1D(ID, ch, 1, hs.energy_short);
        AddCount2D(ID, ch, hs.energy);
        filled++;

        if( (filled & 0xFF) == 0 && budget.elapsed() >= (qint64) maxFillTimeinMilliSec ){
          timeout = true;
          break;
        }
      }

      totalFilled += filled;
      // printf("Digi-%2d ch-%2d | event filled %ld / %ld\n", ID, ch, filled, gap);
    }
  }
  (void) totalFilled;

  isFillingHistograms = false;

}

/// Pump the RateStore from the worker atomics. GUI thread, driven by sampleTimer.
///
/// Why this reads c1[][] and not the widgets: the widget only ever sees a bin array at publish
/// time, and a gate's rate derived from PUBLISHED bins is exact only at bin resolution and only for
/// the last publish. The atomics are the worker's own running counters, so the total here is the
/// same number the plot shows and the gate sum is over the same counts, without waiting for a
/// repaint. Same source, one clock.
///
/// Mounted OR monitored: a channel that is not in a pane has nobody publishing it, but if the
/// monitor window is watching it, its rate still has to be sampled or its trace goes flat.
void SingleHistograms::SampleRates(){
  if( !sampleClock.isValid() ) return;
  const qint64 now = sampleClock.elapsed();

  for( unsigned int i = 0; i < nDigi; i++ ){
    /// Bounded by MaxNumberOfChannel, not just the board's answer: hist[]/c1[]/monitorSelected[] are
    /// all [MaxNumberOfChannel] and nChannels is a bare atoi of what the board reports
    /// (ClassDigitizer2Gen.cpp:940, no clamp). Master's SampleRates has the same shape and the same
    /// exposure; its SetMonitorSelected DOES clamp, so the clamp is master's own convention here.
    const int nCh = std::min(digiManager->GetNChannels(i), (int)MaxNumberOfChannel);
    for( int j = 0; j < nCh; j++ ){
      Histogram1D * w = hist[i][j];
      if( !w ) continue;
      if( !histVisibility[i][j].load(std::memory_order_relaxed) &&
          !monitorSelected[i][j].load(std::memory_order_relaxed) ) continue;

      H1Counts & h = c1[i][j];
      if( h.nBin <= 0 || h.dx <= 0. ) continue;

      /// keep one minute beyond the widest window anyone asks for, so a 5 min window still has its
      /// left bracket after a long run
      const int keepMs = rateBaseMs + 60000;
      const QString sn = QString::number(digiManager->GetSerialNumber(i));

      const QString key = w->RateKey();
      const unsigned long tot = (unsigned long) h.total.load(std::memory_order_relaxed);
      rateStore.Sample(key, now, tot, keepMs);
      /// EVERY tick, not just at registration: SetMeta only decorates a key that already exists,
      /// and Sample() is what creates it -- so a SetMeta made once at key-creation time does
      /// nothing, and a key recreated after a Clear loses its label.
      rateStore.SetMeta(key, i, j, QString("Digi-%1 ch-%2").arg(sn).arg(j));
      w->SetDisplayRate( rateStore.Rate(key, rateBaseMs, rateTmp) ? rateTmp : -1.0 );

      /// Gate sums, from the same atomics. Bin indices are derived from the widget's CURRENT
      /// geometry (h.lo/h.dx are the counts' own, kept in step by ResizeCounts1D), so a rebin
      /// cannot pair a gate with the old bin width.
      for( int k = 0; k < w->GateCount(); k++ ){
        int b0 = int( std::floor((w->GateLow(k)  - h.lo) / h.dx) );
        int b1 = int( std::ceil ((w->GateHigh(k) - h.lo) / h.dx) ) - 1;
        b0 = qBound(0, b0, h.nBin - 1);
        b1 = qBound(0, b1, h.nBin - 1);
        unsigned long sum = 0;
        if( h.c[0] ) for( int b = b0; b <= b1; b++ ) sum += h.c[0][b].load(std::memory_order_relaxed);

        const QString gk = w->GateKey(k);
        rateStore.Sample(gk, now, sum, keepMs);
        rateStore.SetMeta(gk, i, j, QString("Digi-%1 ch-%2  ·  %3").arg(sn).arg(j).arg(w->GateName(k)));
        const bool got = rateStore.Rate(gk, rateBaseMs, rateTmp);
        w->SetGateRate(k, got, rateTmp);
      }
    }
  }
}

/// The ONE shared rate time base. Every instantaneous number in the app is computed over this
/// window; the histogram labels and the gate labels pick it up on the next SampleRates() pass, so
/// there is nothing else to push here -- which is also why the combo write-back guard matters: the
/// settings load calls this, and re-entering the slot would re-save during a load.
void SingleHistograms::SetRateTimeBase(int ms){
  rateBaseMs = qBound(100, ms, 3600000);

  bool oldFlag = isSignalSlotActive;
  isSignalSlotActive = false;
  if( cbRateBase ){
    int index = cbRateBase->findData(rateBaseMs);
    if( index >= 0 ) cbRateBase->setCurrentIndex(index);
  }
  isSignalSlotActive = oldFlag;

  /// The monitor's combo is the SECOND FACE of this one value (master's phrase). Dropped in step
  /// 17 because no monitor existed to receive it; restored with P22. Without this line the two
  /// windows silently disagree: the main window says "1 s", the monitor plots on its own 5 s, and
  /// the numbers on screen are not the same measurement.
  if( rateMonitor ) rateMonitor->SetTimeBase(rateBaseMs, false);   // do not echo back

  /// P21: rateBaseMs is a persisted key ("rateMs"), so changing it dirties the file. Safe against
  /// LoadSetting's own write-back because markSettingsDirty() drops marks while settingsLoading.
  markSettingsDirty();
}

void SingleHistograms::startTimer(){
  /// Sync the fill cursor before the timer runs, same reasoning as the chkIsFillHistogram
  /// connection: everything the ring collected since the last sync (previous-run tail, or the
  /// whole backlog of a run during which filling was off) would otherwise be replayed into
  /// the plots as one sudden burst on the first pass.
  suspendFilling = true;
  WaitForFillToDrain();
  ClearInternalDataCount();
  suspendFilling = false;
  /// One DAQ run == one time zero. The sampling clock restarts AND the store's histories are
  /// wiped, and BOTH are needed: elapsed() goes back to 0 while the stored pairs still carry the
  /// previous run's larger tMs, so without ResetHistory the next Sample() appends a point EARLIER
  /// than its own history -- the prune window goes negative and Rate() computes a negative dt
  /// (it returns false, so the symptom is a rate that has quietly stopped, not a wrong number).
  ///
  /// Master's comment on this pair says the counters "were zeroed by the matching stopTimer".
  /// They are not -- its stopTimer calls ClearInternalDataCount(), which only syncs
  /// lastFilledIndex, byte-identical to ours. ResetHistory() is what makes it correct, so it is
  /// ported and the reasoning is restated here rather than copied.
  sampleClock.restart();
  rateStore.ResetHistory();
  timer->start(maxFillTimeinMilliSec);
  sampleTimer->start(maxFillTimeinMilliSec);
  /// The monitor's DAQ gate (P22). It must not sample while the DAQ is idle -- a monitor left
  /// open over an idle bench would plot a flat 0 Hz line and look like a dead detector rather
  /// than a stopped one. DAQStarted also zeroes the plot's ABSOLUTE time and erases the previous
  /// run's points, so one run == one time zero on BOTH clocks (this one and sampleClock).
  acqRunning = true;
  if( rateMonitor ) rateMonitor->DAQStarted();
  // emit startWorkerTimer(maxFillTimeinMilliSec);
}

void SingleHistograms::stopTimer(){
  // printf("timer stop\n");
  timer->stop();
  sampleTimer->stop();
  // emit stopWorkerTimer();
  isFillingHistograms = false; // this will also break the FillHistogram do-loop
  ClearInternalDataCount();
  /// Last, as master orders it: DAQStopped() takes the last frame of what is on screen, so it
  /// should run after the fill has actually been stopped and the cursors synced, not before.
  acqRunning = false;                      /// freeze the monitor: no sampling, no timer, no pump
  if( rateMonitor ) rateMonitor->DAQStopped();
}


//^============================== the Rate Monitor window (P22)

/// master's `new RateMonitor(digi, nDigi, this)` becomes `digiManager` -- see the ctor comment in
/// RateMonitor.h. Everything below this point is master's, unchanged.
void SingleHistograms::SetInflux(InfluxDB * db, const QString & database){
  influx = db;
  influxDatabase = database;
  if( rateMonitor ) rateMonitor->SetInflux( influx, influxDatabase, influxOut );
}

void SingleHistograms::SetInfluxOut(bool on){
  if( influxOut == on ) return;
  influxOut = on;
  if( rateMonitor ) rateMonitor->SetInflux( influx, influxDatabase, influxOut );
  markSettingsDirty();   /// P21: influxOut is now a persisted key, not session-only (the §2x debt)
}

QString SingleHistograms::TotalRateKey(int d, int ch) const{
  if( d < 0 || d >= (int)nDigi || ch < 0 || ch >= MaxNumberOfChannel ) return QString();
  if( hist[d][ch] == nullptr ) return QString();
  return hist[d][ch]->RateKey();
}

/// GUI-thread only. Snapping the fill cursor is what keeps a freshly watched channel from dumping
/// a whole ring of backlog into the counters at once -- the first sample would then be a huge spike
/// and the rate would read as nonsense for one window. Same fence the pane/rebin paths use.
void SingleHistograms::SetMonitorSelected(int d, int ch, bool on){
  if( d < 0 || d >= (int)nDigi ) return;
  if( ch < 0 || ch >= std::min(digiManager->GetNChannels(d), (int)MaxNumberOfChannel) ) return;

  if( on && !monitorSelected[d][ch].load(std::memory_order_relaxed) ){
    suspendFilling = true;
    WaitForFillToDrain();
    lastFilledIndex[d][ch] = digiManager->GetRingBuffer(d, ch).index();
    suspendFilling = false;
  }
  monitorSelected[d][ch].store(on, std::memory_order_relaxed);
}

void SingleHistograms::ReplotHistograms(){

  // qDebug() << __func__ << "| thread:" << QThread::currentThreadId();

  // The fill timer runs at maxFillTimeinMilliSec; redrawing every visible plot at that
  // rate saturates the GUI thread once the grid gets big, so only replot every
  // replotDivider-th fill. See UpdateRefreshRate().
  replotCounter++;
  if( replotDivider > 1 && (replotCounter % replotDivider) != 0 ) return;

  /// Counts -> widgets happens here and nowhere else. The fill worker only increments the atomic
  /// arrays; every QCustomPlot touch is on this thread. Only mounted panes are published, which
  /// is also the only set the worker bothered to fill.
  int nPane = NumberOfPanes();
  for( int p = 0; p < nPane; p++ ){
    int ID = pane[p].digiID;
    int ch = pane[p].chID;
    if( ID < 0 || ch < 0 ) continue;

    if( ch == digiManager->GetNChannels(ID) ){
      if( hist2D[ID] ){
        PublishHist2D(ID);
        hist2D[ID]->UpdatePlot();
      }
    }else{
      if( hist[ID][ch] ){
        PublishHist1D(ID, ch);
        hist[ID][ch]->UpdatePlot();
      }
    }
  }


}

void SingleHistograms::showEvent(QShowEvent * event){
  QMainWindow::showEvent(event);
  windowVisible = true;
}

void SingleHistograms::hideEvent(QHideEvent * event){
  QMainWindow::hideEvent(event);
  windowVisible = false;
}

//^======================================================== settings json (P21)
//^ Ported from origin/master's TIP (the layer is `b275b6f`, finished by `9cf6f54`), with one
//^ translation: master holds a `Digitizer2Gen ** digi` and calls `digi[i]->GetSerialNumber()`;
//^ this branch goes through the broker abstraction (`digiManager->GetSerialNumber(i)`). Six call
//^ sites, all mechanical. Everything else is master's, verbatim -- including the 2D "-2" guard-cell
//^ convention, the geomSame/no-op Rebin guards and the gates-replaced-not-appended rule, each of
//^ which carries its own comment explaining a bug it prevents.
//^
//^ TWO DEVIATIONS from master, both required by Ryan's ruling of 2026-12-17 (§10d-3):
//^   1. the migrated .txt is REMOVED, not renamed to ".bak";
//^   2. therefore the conversion REFUSES on any parse failure, and the removal happens only after
//^      the json is verifiably on disk. With no .bak there is no undo, so both are load-bearing.
QByteArray SingleHistograms::buildSettingsJson(){
  DebugPrint("%s", "SingleHistograms");

  QJsonObject root;
  root["formatVersion"] = 2;

  QJsonObject split;
  split["rows"] = splitRows;
  split["cols"] = splitCols;
  root["split"] = split;

  QJsonObject refresh;
  refresh["auto"] = chkAutoRefresh->isChecked();
  refresh["ms"]   = (int)sbRefresh->value();
  root["refresh"] = refresh;

  //^---- the rate time base is ONE global value (formatVersion 2), not per-channel (was v1).
  root["rateMs"] = rateBaseMs;

  //^---- the auto-save preference travels with the settings it controls
  root["autoSave"] = ( chkAutoSave && chkAutoSave->isChecked() );
  root["autoSaveMs"] = ( sbAutoSaveQuietMs ? (int) sbAutoSaveQuietMs->value() : 1500 );
  root["influxOut"]  = influxOut;

  //^---- spectra & gates, keyed by serial number (not board index), so they survive a
  //^     change of digitizer enumeration order -- same convention as the legacy txt.
  //^     The 2D geometry keeps the legacy -2 convention: the two guard cells Rebin() adds
  //^     are stripped here and re-added by Rebin() on load.
  QJsonArray digitizers;
  for( unsigned int i = 0; i < nDigi; i++){
    QJsonObject digiObj;
    digiObj["serial"] = (int)digiManager->GetSerialNumber(i);

    QJsonArray channels;
    for( int ch = 0; ch < digiManager->GetNChannels(i); ch++){
      Histogram1D * h = hist[i][ch];
      if( !h ) continue;
      QJsonObject co;
      co["ch"]   = ch;
      co["bins"] = h->GetNBin();
      co["xMin"] = h->GetXMin();
      co["xMax"] = h->GetXMax();

      QJsonArray gates;
      for( int k = 0; k < h->GateCount(); k++ ){
        QJsonObject go;
        go["id"]    = h->GateId(k);      // carries the RateStore key across restarts
        go["name"]  = h->GateName(k);
        go["low"]   = h->GateLow(k);
        go["high"]  = h->GateHigh(k);
        go["color"] = h->GateColor(k).name(QColor::HexRgb);   // picker-chosen; absent = palette
        gates.append(go);
      }
      co["gates"] = gates;
      channels.append(co);
    }
    digiObj["channels"] = channels;

    QJsonObject s2;
    s2["nx"]   = hist2D[i]->GetXNBin() - 2;
    s2["xMin"] = hist2D[i]->GetXMin();
    s2["xMax"] = hist2D[i]->GetXMax();
    s2["ny"]   = hist2D[i]->GetYNBin() - 2;
    s2["yMin"] = hist2D[i]->GetYMin();
    s2["yMax"] = hist2D[i]->GetYMax();
    digiObj["spectrum2D"] = s2;

    digitizers.append(digiObj);
  }
  root["digitizers"] = digitizers;

  //^---- the split-grid layout, sources keyed by SN like the sections above
  QJsonArray panes;
  for( int p = 0; p < NumberOfPanes(); p++ ){
    QJsonObject po;
    po["pane"]   = p;
    po["serial"] = pane[p].digiID >= 0 ? (int)digiManager->GetSerialNumber(pane[p].digiID) : -1;
    po["ch"]     = pane[p].chID;
    panes.append(po);
  }
  root["panes"] = panes;

  return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

//^======================================================== auto save
//^ tmp file + rename(2): the reader either sees the old file or the new one, never a
//^ half-written document. Used by the writer thread AND the blocking flush.
static bool writeSettingsFile(const QString & path, const QByteArray & data){
  const QString tmp = path + ".tmp";
  QFile f(tmp);
  bool ok = f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
  f.flush();
  f.close();
  if( ok ) ok = ( 0 == ::rename( tmp.toLocal8Bit().constData(), path.toLocal8Bit().constData() ) );
  if( !ok ) QFile::remove(tmp);
  return ok;
}

//^ Save = build here (reads widgets), write on a one-shot thread (may be NFS). The manual
//^ button lands here; markSettingsDirty()/the timer reach it through the same path.
void SingleHistograms::SaveSetting(){
  if( settingsDirty ){ settingsDirty = false; if( autoSaveTimer ) autoSaveTimer->stop(); }
  writeJsonAsync( buildSettingsJson() );
}

void SingleHistograms::writeJsonAsync(const QByteArray & data){
  if( fileWriterBusy.exchange(true) ){        // a write is in flight: coalesce, newest wins
    filePendingData = data;
    filePending = true;
    return;
  }
  QThread * t = QThread::create([ this, path = settingPath, data ](){
    const bool ok = writeSettingsFile( path, data );
    QMetaObject::invokeMethod( this, [this, ok](){ onWriteDone(ok); }, Qt::QueuedConnection );
  });
  connect( t, &QThread::finished, t, &QObject::deleteLater );
  t->start();
}

void SingleHistograms::onWriteDone(bool ok){
  if( !ok ) printf("SaveSetting: FAILED to write %s\n", settingPath.toStdString().c_str());
  else      printf("Saved Histogram Settings to %s\n",   settingPath.toStdString().c_str());
  fileWriterBusy.store(false);
  if( filePending ){
    filePending = false;
    const QByteArray d = filePendingData;
    filePendingData.clear();
    writeJsonAsync(d);
  }
}

//^ Any settings-affecting change routes through here. Quiet-period debounce: flush 1.5 s
//^ after the LAST mark, with a 5 s cap from the FIRST so endless editing still lands on
//^ disk. When the checkbox is off the marks are simply dropped (button + dtor still save).
void SingleHistograms::markSettingsDirty(){
  if( settingsLoading ) return;   // LoadSetting's own restores must not re-dirty
  if( !chkAutoSave || !chkAutoSave->isChecked() ) return;
  if( !settingsDirty ){
    settingsDirty = true;
    dirtyClock.restart();
    dirtyFirstMs = 0;
    dirtyMarkMs  = 0;
    if( autoSaveTimer && !autoSaveTimer->isActive() ) autoSaveTimer->start(250);
  }else{
    dirtyMarkMs = dirtyClock.elapsed();
  }
}

//^ the autoSaveTimer tick (250 ms poll while dirty). Quiet = "wait time before Auto save"
//^ spinbox; the cap, max(5 s, 2x quiet), bounds how long endless editing can postpone it.
void SingleHistograms::autoSaveTick(){
  if( !settingsDirty ) return;
  const qint64 quiet = sbAutoSaveQuietMs ? (qint64) sbAutoSaveQuietMs->value() : 1500;
  const qint64 cap   = qMax( 5000, 2 * quiet );
  const qint64 now = dirtyClock.elapsed();
  if( now - dirtyMarkMs >= quiet || now - dirtyFirstMs >= cap ){
    settingsDirty = false;
    if( autoSaveTimer ) autoSaveTimer->stop();
    writeJsonAsync( buildSettingsJson() );
  }
}

//^ Final state, always written, always synchronously: the last thing the window ever does
//^ with its settings. Waits briefly for an in-flight async write, then owns the file.
//^ Returns whether the file landed -- DEVIATION from master, which discards the result: the
//^ legacy migration must not delete the .txt unless the .json provably exists.
bool SingleHistograms::flushSettingsBlocking(){
  settingsDirty = false;
  if( autoSaveTimer ) autoSaveTimer->stop();
  QElapsedTimer w; w.start();
  while( fileWriterBusy.load() && w.elapsed() < 1000 ) QThread::msleep(2);
  const QByteArray d = buildSettingsJson();
  if( !writeSettingsFile(settingPath, d) ){
    printf("%s|cannot write %s\n", __func__, settingPath.toStdString().c_str());
    return false;
  }
  return true;
}

//^======================================================== LoadSetting (JSON)
//^ The settings live in HistogramSettings.json (see buildSettingsJson for the schema). A legacy
//^ HistogramSettings.txt is parsed by the frozen ApplyLegacyTxtSettings() below, migrated to
//^ json, and -- per Ryan 2026-12-17 -- REMOVED rather than renamed to .bak. Apply order matters:
//^ split FIRST (it creates the panes the PANE entries address), then refresh, then per-board
//^ geometry/gates, then pane sources (fenced against the fill worker like every other
//^ lastFilledIndex/Rebin touch). Each Rebin is wrapped in AboutToRebin/ReBinned, the same pair
//^ the right-click menu emits, so a LoadSetting mid-run resizes the count arrays safely instead
//^ of relying on the old "runs before the worker starts" assumption.
void SingleHistograms::LoadSetting(){
  DebugPrint("%s", "SingleHistograms");

  //^ Everything this function applies (Rebin, Clear/RestoreGate, SetPaneSource,
  //^ SetRateTimeBase, refresh) is a markSettingsDirty() source; suppress marking for the
  //^ whole load so opening the app never rewrites the file it just read. RAII: early
  //^ returns (missing/corrupt file, migration) still clear it.
  struct LoadGuard { SingleHistograms * s; ~LoadGuard(){ s->settingsLoading = false; } } _lg{this};
  settingsLoading = true;

  QFile file(settingPath);
  if( !file.exists() ){
    QFile legacy(legacySettingPath);
    if( legacy.exists() ){
      //^ DEVIATION from master (which renames the txt to .bak and proceeds regardless): with no
      //^ copy kept, BOTH halves must hold before the txt goes -- the parse must have reached its
      //^ terminator, and the json must be verifiably on disk. Anything less keeps the txt and
      //^ says so, because a bad read would otherwise cost the operator their layout with no undo.
      QList<int> txtSerials;
      if( !ApplyLegacyTxtSettings(legacy, &txtSerials) ){
        printf("HistogramSettings: legacy txt did not parse completely -- NOT migrating, %s kept\n",
               legacySettingPath.toStdString().c_str());
        return;
      }

      //^ The json is written from the BOARDS THAT ARE PRESENT NOW (buildSettingsJson loops nDigi).
      //^ If the txt described a board that is not connected, that board's whole section -- its
      //^ geometry, its gates, its panes -- has nowhere to go, and the json would be a SILENTLY
      //^ SMALLER document than the txt it replaces. master survives this by keeping the .bak;
      //^ with no .bak (Ryan 2026-12-17) it is unrecoverable, so refuse and say which board.
      //^ This is not only a migration concern: it is what stops a test or a headless run -- which
      //^ opens with no board at all -- from flattening an operator's layout to an empty json and
      //^ then deleting the file that held it.
      QString missing;
      for( int sn : txtSerials ){
        bool present = false;
        for( unsigned int i = 0; i < nDigi; i++ )
          if( sn == (int)digiManager->GetSerialNumber(i) ){ present = true; break; }
        if( !present ) missing += (missing.isEmpty() ? "" : ", ") + QString::number(sn);
      }
      if( !missing.isEmpty() ){
        printf("HistogramSettings: legacy txt names serial %s which is NOT connected -- NOT migrating, %s kept\n",
               missing.toStdString().c_str(), legacySettingPath.toStdString().c_str());
        return;
      }

      if( !flushSettingsBlocking() ){        // SYNC: the json must exist before the txt is removed
        printf("HistogramSettings: json flush failed -- NOT migrating, %s kept\n",
               legacySettingPath.toStdString().c_str());
        return;
      }
      if( QFile::remove(legacySettingPath) )
        printf("HistogramSettings: migrated legacy txt to json, legacy removed\n");
      else
        printf("HistogramSettings: migrated legacy txt to json (legacy remove FAILED, json now wins)\n");
    }
    return;
  }

  if( !file.open(QIODevice::ReadOnly) ){
    printf("%s|cannot open %s\n", __func__, settingPath.toStdString().c_str());
    return;
  }
  const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
  file.close();
  if( !doc.isObject() ){
    printf("%s|%s is not a JSON object -- starting with defaults\n", __func__, settingPath.toStdString().c_str());
    return;
  }
  const QJsonObject root = doc.object();

  //^---- split, then refresh
  const QJsonObject split = root["split"].toObject();
  if( !split.isEmpty() ) ApplySplit( split["rows"].toInt(1), split["cols"].toInt(1), false );

  const QJsonObject refresh = root["refresh"].toObject();
  if( !refresh.isEmpty() ){
    bool oldFlag = isSignalSlotActive;
    isSignalSlotActive = false;
    chkAutoRefresh->setChecked( refresh["auto"].toBool(true) );
    sbRefresh->setValue( refresh["ms"].toInt(SingleHistogramFillingTime) );
    isSignalSlotActive = oldFlag;
  }

  //^---- the rate time base: v2 stores ONE global value; a v1 file kept it per channel --
  //^     there, the LONGEST window wins, so nothing that was integrated is under-retained.
  int baseMs = root["rateMs"].toInt(-1);
  if( baseMs <= 0 ){
    for( const QJsonValue & dv : root["digitizers"].toArray() ){
      for( const QJsonValue & cv : dv.toObject()["channels"].toArray() )
        baseMs = qMax( baseMs, cv.toObject()["rateMs"].toInt(0) );
    }
  }
  if( baseMs > 0 ) SetRateTimeBase( baseMs );

  //^---- the auto-save preference travels with the file (absent = on). The signal guard
  //^     keeps this write-back from marking the settings dirty the moment they were read.
  influxOut = root["influxOut"].toBool( influxOut );
  if( rateMonitor ) rateMonitor->SetInflux( influx, influxDatabase, influxOut );

  if( chkAutoSave ){
    bool oldFlag = isSignalSlotActive;
    isSignalSlotActive = false;
    chkAutoSave->setChecked( root["autoSave"].toBool(true) );
    if( sbAutoSaveQuietMs ){
      sbAutoSaveQuietMs->setValue( root["autoSaveMs"].toInt(1500) );
      sbAutoSaveQuietMs->setEnabled( chkAutoSave->isChecked() );
    }
    isSignalSlotActive = oldFlag;
  }

  //^---- per-board geometry + gates
  const QJsonArray digitizers = root["digitizers"].toArray();
  for( const QJsonValue & dv : digitizers ){
    const QJsonObject dObj = dv.toObject();
    const int sn = dObj["serial"].toInt(-1);
    int d = -1;
    for( unsigned int i = 0; i < nDigi; i++ ) if( sn == (int)digiManager->GetSerialNumber(i) ){ d = i; break; }
    if( d < 0 ) continue;   // a board that is not present now: skip its whole section

    const QJsonArray channels = dObj["channels"].toArray();
    for( const QJsonValue & cv : channels ){
      const QJsonObject co = cv.toObject();
      const int ch = co["ch"].toInt(-1);
      if( ch < 0 || ch >= digiManager->GetNChannels(d) ) continue;
      Histogram1D * h = hist[d][ch];
      if( !h ) continue;

      const int    bins = co["bins"].toInt(h->GetNBin());
      const double lo   = co["xMin"].toDouble(h->GetXMin());
      const double hi   = co["xMax"].toDouble(h->GetXMax());
      //^---- Rebin only when the geometry actually moved: Rebin() zeroes the plot and
      //^     EndHistogramEdit() resizes (zeroing) the count arrays, so an unconditional
      //^     re-apply on every window reopen threw away accumulated counts that came from
      //^     the same file we saved. JSON doubles round-trip exactly, so == is the right
      //^     test; the constructor pass sees defaults and rebin still runs there.
      const bool geomSame = ( bins == h->GetNBin() ) && ( lo == h->GetXMin() ) && ( hi == h->GetXMax() );
      if( bins > 0 && hi > lo && !geomSame ){
        emit h->AboutToRebin();
        h->Rebin(bins, lo, hi);
        emit h->ReBinned();
      }
      //^---- (v1 "rateMs" is gone: the time base is global, applied above.)

      //^---- The gates are REPLACED, not appended. MainWindow::OpenSingleHistograms() runs this on
      //^     an already-populated window whose gates came from a previous LoadSetting, and
      //^     RestoreGate() always creates -- without this clear every reopen doubles the list
      //^     (a real file once held Gate-6/Gate-8 twice). ClearGates() emits GateDeleted per
      //^     gate, so the dropped RateStore histories go with them and the monitor picker
      //^     loses them on its next refresh.
      //^     An identical gate list is left ALONE: clearing also drops the store histories,
      //^     and the reopened window would restart every gate rate from (gathering...).
      const QJsonArray fileGates = co["gates"].toArray();
      bool gatesSame = ( fileGates.size() == h->GateCount() );
      for( int k = 0; k < fileGates.size() && gatesSame; k++ ){
        const QJsonObject go = fileGates[k].toObject();
        // a pre-colour file carries no "color": compare against the palette it rendered with
        const QString colSaved = go.contains("color") ? go["color"].toString()
                                                      : Histogram1D::gateColor( go["id"].toInt(-2) ).name( QColor::HexRgb );
        gatesSame = go["id"].toInt(-2)    == h->GateId(k)
                 && go["name"].toString() == h->GateName(k)
                 && go["low"].toDouble()  == h->GateLow(k)
                 && go["high"].toDouble() == h->GateHigh(k)
                 && colSaved.compare( h->GateColor(k).name(QColor::HexRgb), Qt::CaseInsensitive ) == 0;
      }
      if( !gatesSame ){
        h->ClearGates();
        for( const QJsonValue & gv : fileGates ){
          const QJsonObject go = gv.toObject();
          h->RestoreGate( go["id"].toInt(-1), go["name"].toString(),
                          go["low"].toDouble(), go["high"].toDouble(),
                          go["color"].toString() );
        }
        // Rebin + Clear/Restore redraw themselves per step, but the PUBLISHED curve still
        // shows the old geometry until the next tick -- which never comes with ACQ stopped.
        h->replot();
      }
    }

    const QJsonObject s2 = dObj["spectrum2D"].toObject();
    if( !s2.isEmpty() && hist2D[d] ){
      //^---- same no-op guard as the 1D geometry above (keep the accumulated 2D counts)
      const bool same2D = s2["nx"].toInt(-2)    == hist2D[d]->GetXNBin() - 2
                       && s2["xMin"].toDouble() == hist2D[d]->GetXMin()
                       && s2["xMax"].toDouble() == hist2D[d]->GetXMax()
                       && s2["ny"].toInt(-2)    == hist2D[d]->GetYNBin() - 2
                       && s2["yMin"].toDouble() == hist2D[d]->GetYMin()
                       && s2["yMax"].toDouble() == hist2D[d]->GetYMax();
      if( !same2D ){
        emit hist2D[d]->AboutToRebin();
        hist2D[d]->Rebin( s2["nx"].toInt(1),  s2["xMin"].toDouble(0.),   s2["xMax"].toDouble(1.),
                          s2["ny"].toInt(1),  s2["yMin"].toDouble(0.),   s2["yMax"].toDouble(1.) );
        emit hist2D[d]->ReBinned();
        hist2D[d]->replot();   // same idle-canvas argument as the 1D loop
      }
    }
  }

  //^---- pane sources, fenced like every other GUI-thread write of lastFilledIndex
  const QJsonArray panes = root["panes"].toArray();
  for( const QJsonValue & pv : panes ){
    const QJsonObject po = pv.toObject();
    const int p  = po["pane"].toInt(-1);
    const int sn = po["serial"].toInt(-1);
    const int ch = po["ch"].toInt(-1);
    if( p < 0 || p >= NumberOfPanes() ) continue;

    int d = -1;
    for( unsigned int i = 0; i < nDigi; i++ ) if( sn == (int)digiManager->GetSerialNumber(i) ){ d = i; break; }

    suspendFilling = true;
    WaitForFillToDrain();
    SetPaneSource(p, d, ch);
    suspendFilling = false;
  }

  // Gates were (re)created/restored above and each announces its key; make sure the monitor
  // picker reflects them even if it was already open when this file was reloaded.
  if( rateMonitor ) rateMonitor->RefreshStorePicker();
}

//^======================================================== legacy txt reader (frozen)
//^ Kept verbatim from the pre-JSON LoadSetting for the one-time migration. Do not extend;
//^ new fields go into the JSON reader/writer above.
//^ Returns whether the file PARSED COMPLETELY -- DEVIATION from master (void): the migration
//^ deletes this file, so it has to know whether it read a whole one. A txt truncated by a crash
//^ mid-write, or one that never reaches the `##==========` terminator our writer emits, returns
//^ false and is left in place.
bool SingleHistograms::ApplyLegacyTxtSettings(QFile & file, QList<int> * seenSerial){

  if( !file.open(QIODevice::Text | QIODevice::ReadOnly) ){
    printf("%s|cannot open HistogramSettings.txt\n", __func__);
    return false;
  }

  bool sawTerminator = false;

  QTextStream in(&file);
  QString line = in.readLine();

  int digiSN = 0;
  int digiID = -1;
  bool inPanelSection = false;

  while ( !line.isNull() ){
    if( line.contains("##========== ") ){ sawTerminator = true; break; }
    if( line.contains("//") ){
      line = in.readLine(); // must advance, or this loop hangs the GUI
      continue;
    }

    if( line.contains("####### PANEL") ){
      inPanelSection = true;
      digiID = -1;
      line = in.readLine();
      continue;
    }

    if( line.contains("======= ") ){
      inPanelSection = false;
      digiSN = line.mid(7).toInt();
      if( seenSerial && !seenSerial->contains(digiSN) ) seenSerial->append(digiSN);

      digiID = -1;
      for( unsigned int i = 0; i < nDigi; i++){
        if( digiSN == (int)digiManager->GetSerialNumber(i) ) {
          digiID = i;
          break;
        }
      }
      line = in.readLine();
      continue;
    }

    QStringList list = line.split(QRegularExpression("\\s+"));
    list.removeAll("");

    if( inPanelSection ){
      //^---- the split-grid layout, written by SaveSetting()
      if( list.count() == 3 && list[0] == "ROWS_COLS" ){
        ApplySplit(list[1].toInt(), list[2].toInt(), false); // sources come from the PANE lines
      }

      if( list.count() == 3 && list[0] == "REFRESH" ){
        bool oldFlag = isSignalSlotActive;
        isSignalSlotActive = false;
        chkAutoRefresh->setChecked( list[1].toInt() != 0 );
        sbRefresh->setValue( list[2].toInt() );
        isSignalSlotActive = oldFlag;
      }

      if( list.count() == 4 && list[0] == "PANE" ){
        int p  = list[1].toInt();
        int sn = list[2].toInt();
        int ch = list[3].toInt();

        if( seenSerial && sn >= 0 && !seenSerial->contains(sn) ) seenSerial->append(sn);

        int d = -1;
        for( unsigned int i = 0; i < nDigi; i++){
          if( sn == (int)digiManager->GetSerialNumber(i) ) {
            d = i;
            break;
          }
        }

        if( 0 <= p && p < NumberOfPanes() ){
          suspendFilling = true;
          WaitForFillToDrain();
          SetPaneSource(p, d, ch);
          suspendFilling = false;
        }
      }

      line = in.readLine();
      continue;
    }

    if( digiID >= 0 && !list.isEmpty() ){

      QVector<float> data;
      for( int i = 0; i < list.count(); i++){
        data.push_back(list[i].toFloat());
      }

      /// Size first, so each guard stands on its own rather than leaning on the isEmpty() above.
      if( data.size() >= 4 && 0 <= data[0] && data[0] < digiManager->GetNChannels(digiID) ){
        Histogram1D * hh = hist[digiID][int(data[0])];
        /// Fenced exactly like the JSON reader's Rebins. Today this only ever runs from the
        /// constructor (worker not started yet), but an unfenced Rebin() frees the yList the
        /// fill worker indexes -- the pair below is what makes the call site safe in principle.
        if( hh ){ emit hh->AboutToRebin(); hh->Rebin(data[1], data[2], data[3]); emit hh->ReBinned(); }
      }

      if( data.size() == 7 && int(data[0]) == digiManager->GetNChannels(digiID) ){
        emit hist2D[digiID]->AboutToRebin();
        hist2D[digiID]->Rebin(int(data[1]), data[2], data[3], int(data[4]), data[5], data[6]);
        emit hist2D[digiID]->ReBinned();
      }

    }

    line = in.readLine();
  }

  file.close();
  return sawTerminator;
}

void SingleHistograms::closeEvent(QCloseEvent * event){
  if( rateMonitor ) rateMonitor->close();
  QMainWindow::closeEvent(event);
}


QVector<int> SingleHistograms::generateNonRepeatedCombination(int size) {
  QVector<int> combination;
  for (int i = 0; i < size; ++i) combination.append(i);

  for (int i = 0; i < size - 1; ++i) {
    int j = QRandomGenerator::global()->bounded(i, size);
    combination.swapItemsAt(i, j);
  }
  return combination;
}