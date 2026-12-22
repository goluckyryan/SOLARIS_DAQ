#include "mainwindow.h"
#include <chrono>

#include <zmq.h>
#include <QLabel>
#include <QGridLayout>
#include <QDialog>
#include <QFileDialog>
#include <QStorageInfo>
#include <QMessageBox>
#include <QFileInfo>
#include <QTextDocumentFragment>
#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QVariant>
#include <QCoreApplication>
//#include <QChartView>
//#include <QValueAxis>
#include <QStandardItemModel>
#include <QTableWidget>          // PromptSettingsRestore's difference list
#include <QHeaderView>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QPushButton>
#include <QApplication>
#include <QDateTime>
#include <QProcess>
#include <QScreen>
#include <QIntValidator>

#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include <unistd.h>
#include <algorithm>

/// The experiment name is used as a git branch, a folder name under masterExpDataPath, a value in
/// expName.sh (which analysis scripts `source`), part of every raw file name, and a quoted
/// InfluxDB field. Letters, digits, '.', '_' and '-' are safe in all of them. On top of that, git
/// refuses a name ending in '.' or ".lock" or holding "..", and a leading '-' would read as an
/// option to git and the shell. Returns false with the reason in `why`.
static bool CheckExpName(const QString & name, QString & why){
  static const QRegularExpression allowed("^[A-Za-z0-9._-]+$");
  if( name.isEmpty() )                          { why = "it is empty."; return false; }
  if( name.size() > 64 )                        { why = "it is longer than 64 characters."; return false; }
  if( !allowed.match(name).hasMatch() )         { why = "use only letters, digits, '.', '_' and '-'."; return false; }
  if( !name[0].isLetterOrNumber() )             { why = "it must start with a letter or a digit."; return false; }
  if( name.endsWith('.') || name.endsWith(".lock") || name.contains("..") ){
    why = "git does not accept a name ending in '.' or '.lock', or containing '..'."; return false;
  }
  if( name.compare("HEAD", Qt::CaseInsensitive) == 0 ){ why = "HEAD is reserved by git."; return false; }
  return true;
}

/// The InfluxDB line for a run start/stop or experiment change:
///   RunID,start=<0|1> value=<runID>,expName="<expName>",comment="<comment>"
///
/// Five call sites used to build this by hand, and all five had the same two problems:
///
///  1. NO ESCAPING. Only spaces were handled, so a comment containing a double-quote closed the
///     tag early, which breaks the line -- and InfluxDB rejects a WHOLE BATCH containing a
///     malformed line. One operator typing a quote in a run comment therefore discarded every
///     channel's scalar points for that write, not just the comment. A newline did the same thing
///     more quietly.
///  2. THREE OF THE FIVE MUTATED THE MEMBER IN PLACE.  startComment.replace(' ', '_')  edited the
///     member that the elog also reads (SetVar("StartComment", startComment) near :3020), so after
///     a run the run record showed the comment with underscores where the operator typed spaces.
///     The other two sites were already wrapped in a temporary QString(...) -- which is how the
///     bug hid: it looked handled.
///
/// Quoting is InfluxDB::QuoteField's job (master:9adf1c5); the space->'_' is kept here because
/// Grafana renders tag values literally and the '_' convention is this project's, not the
/// protocol's. Applied to a COPY always -- the argument is const, so in-place mutation is now a
/// compile error rather than a silent edit of the run record.
static std::string RunIDLine(bool start, int id, const QString & experiment, const QString & comment){
  auto Quoted = [](const QString & text){
    std::string s = InfluxDB::QuoteField(text.toStdString());
    std::replace(s.begin(), s.end(), ' ', '_');
    return s;
  };
  return std::string("RunID,start=") + (start ? "1" : "0") + " value=" + std::to_string(id)
         + ",expName=" + Quoted(experiment) + ",comment=" + Quoted(comment);
}


MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent){

  setWindowTitle("FSU SOLARIS DAQ");
  setGeometry(500, 100, 1000, 500);
  QIcon icon("GUI/SOLARIS_favicon.png");
  setWindowIcon(icon);

  programPath = QDir::currentPath();

  nDigi = 0;
  nDigiConnected = 0;
  digiManager = nullptr;
  digiSetting = nullptr;
  influx = nullptr;

  elog = new Elog(this);
  connect(elog, &Elog::logMsg, this, &MainWindow::LogMsg);

  elogTemplate = new ElogTemplate();
  runFolderPath = "";
  { /// give the user something to edit the first time the program runs here
    QFile templateFile(programPath + "/" + defaultElogTemplateFileName);
    if( !templateFile.exists() && templateFile.open(QIODevice::Text | QIODevice::WriteOnly) ){
      printf("-------- create %s\n", templateFile.fileName().toStdString().c_str());
      templateFile.write(ElogTemplate::DefaultTemplate().toUtf8());
      templateFile.close();
    }
  }
  for( int i = 0; i < MaxNumberOfDigitizer; i++){
    oldAcceptedTimeNs[i] = 0;
    for( int ch = 0; ch < MaxNumberOfChannel; ch++){
      lastTrgRate[i][ch] = 0;
      lastAcceptRate[i][ch] = 0;
      oldAcceptedCount[i][ch] = 0;
    }
  }

  runTimer = new QTimer();
  needManualComment = true;
  ACQStopButtonPressed = false;
  isACQRunning = false;

  {
    scalarOutputInflux = false;
    scalar = new QMainWindow(this);
    scalar->setWindowTitle("Scalar");
    scalar->setGeometry(0, 0, 1000, 800);

    QScrollArea * scopeScroll = new QScrollArea(scalar);
    scalar->setCentralWidget(scopeScroll);
    scopeScroll->setWidgetResizable(true);
    scopeScroll->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    QWidget * layoutWidget = new QWidget(scalar);
    scopeScroll->setWidget(layoutWidget);

    scalarLayout = new QGridLayout(layoutWidget);
    scalarLayout->setSpacing(0);
    scalarLayout->setAlignment(Qt::AlignTop);

    leTrigger = nullptr;
    leAccept = nullptr;
    lbFileSize = nullptr;

    scalarThread = new TimingThread(); // 2 sec is default
    //scalarThread->SetWaitTimeSec(2); 
    connect(scalarThread, &TimingThread::TimeUp, this, &MainWindow::UpdateScalar);

  }
  
  solarisSetting = nullptr;
  scope = nullptr;
  digiSetting = nullptr;
  singleHistograms = nullptr;
  analyzer = nullptr;

  QWidget * mainLayoutWidget = new QWidget(this);
  setCentralWidget(mainLayoutWidget);
  QVBoxLayout * layoutMain = new QVBoxLayout(mainLayoutWidget);
  mainLayoutWidget->setLayout(layoutMain);

  {//====================== General
    QGroupBox * box1 = new QGroupBox("General", mainLayoutWidget);
    layoutMain->addWidget(box1);

    QGridLayout * layout1 = new QGridLayout(box1);

    bnProgramSettings = new QPushButton("Program Settings", this);
    connect(bnProgramSettings, &QPushButton::clicked, this, &MainWindow::ProgramSettingsPanel);

    bnNewExp = new QPushButton("New/Change/Reload Exp", this);
    connect(bnNewExp, &QPushButton::clicked, this, &MainWindow::SetupNewExpPanel);

    QLabel * lExpName = new QLabel("Exp Name ", this);
    lExpName->setAlignment(Qt::AlignRight | Qt::AlignCenter);

    leExpName = new QLineEdit("<Exp Name>", this);
    leExpName->setAlignment(Qt::AlignHCenter);
    leExpName->setReadOnly(true);

    bnOpenScope = new QPushButton("Open scope", this);
    bnOpenScope->setEnabled(false);
    connect(bnOpenScope, &QPushButton::clicked, this, &MainWindow::OpenScope);

    bnOpenDigitizers = new QPushButton("Open Digitizers", this);
    connect(bnOpenDigitizers, &QPushButton::clicked, this, &MainWindow::OpenDigitizers);

    bnCloseDigitizers = new QPushButton("Close Digitizers", this);
    bnCloseDigitizers->setEnabled(false);
    connect(bnCloseDigitizers, &QPushButton::clicked, this, [=](){ CloseDigitizers(true); });
  
    bnDigiSettings = new QPushButton("Digitizers Settings", this);
    bnDigiSettings->setEnabled(false);
    connect(bnDigiSettings, &QPushButton::clicked, this, &MainWindow::OpenDigitizersSettings);

    bnSOLSettings = new QPushButton("SOLARIS Settings", this);
    bnSOLSettings->setEnabled(false);
    connect(bnSOLSettings, &QPushButton::clicked, this, &MainWindow::OpenSOLARISpanel);

    bnSyncHelper = new QPushButton("Sync Helper (Not Set)", this);
    bnSyncHelper->setEnabled(false);
    connect(bnSyncHelper, &QPushButton::clicked, this, &MainWindow::OpenSyncHelper);

    bnSingleHistograms = new QPushButton("Single Spectra", this);
    bnSingleHistograms->setEnabled(false);
    connect(bnSingleHistograms, &QPushButton::clicked, this, &MainWindow::OpenSingleHistograms);

    bnAnalyzer = new QPushButton("Analyzer", this);
    bnAnalyzer->setEnabled(false);
    connect(bnAnalyzer, &QPushButton::clicked, this, &MainWindow::OpenAnalyzer);

    layout1->addWidget(bnProgramSettings, 0, 0);
    layout1->addWidget(bnNewExp, 0, 1);
    layout1->addWidget(lExpName, 0, 2);
    layout1->addWidget(leExpName, 0, 3);

    layout1->addWidget(bnSyncHelper, 1, 0);
    layout1->addWidget(bnOpenDigitizers, 1, 1);
    layout1->addWidget(bnCloseDigitizers, 1, 2, 1, 2);

    layout1->addWidget(bnOpenScope, 2, 0);
    layout1->addWidget(bnDigiSettings, 2, 1);
    layout1->addWidget(bnSOLSettings, 2, 2, 1, 2);

    layout1->addWidget(bnSingleHistograms, 3, 0);
    layout1->addWidget(bnAnalyzer, 3, 1);

    layout1->setColumnStretch(0, 2);
    layout1->setColumnStretch(1, 2);
    layout1->setColumnStretch(2, 1);
    layout1->setColumnStretch(3, 1);

  }

  {//====================== ACD control
    QGroupBox * box2 = new QGroupBox("ACQ control", mainLayoutWidget);
    layoutMain->addWidget(box2);

    QGridLayout * layout2 = new QGridLayout(box2);
    
    QLabel * lbRawDataPath = new QLabel("Raw Data Path : ", this);
    lbRawDataPath->setAlignment(Qt::AlignRight | Qt::AlignCenter);
    leRawDataPath = new QLineEdit(this);
    leRawDataPath->setReadOnly(true);
    leRawDataPath->setStyleSheet("background-color: #F3F3F3;");
    
    bnOpenScalar = new QPushButton("Open Scalar", this);
    bnOpenScalar->setEnabled(false);
    connect(bnOpenScalar, &QPushButton::clicked, this, &MainWindow::OpenScaler);

    QLabel * lbRunID = new QLabel("Run ID : ", this); 
    lbRunID->setAlignment(Qt::AlignRight | Qt::AlignCenter);

    leRunID = new QLineEdit(this);
    leRunID->setAlignment(Qt::AlignHCenter);
    leRunID->setReadOnly(true);
    leRunID->setStyleSheet("background-color: #F3F3F3;");

    chkSaveRun = new QCheckBox("Save Run", this);
    chkSaveRun->setChecked(false);
    chkSaveRun->setEnabled(false);
    connect(chkSaveRun, &QCheckBox::clicked, this, [=]() { cbAutoRun->setEnabled(chkSaveRun->isChecked()); });

    cbAutoRun = new QComboBox(this);
    cbAutoRun->addItem("Single infinte",  0);
    cbAutoRun->addItem("Single  1 min",   1);
    cbAutoRun->addItem("Single 30 mins", 30);
    cbAutoRun->addItem("Single 60 mins", 60);
    cbAutoRun->addItem("Single 2 hrs",  120);
    cbAutoRun->addItem("Single 3 hrs",  180);
    cbAutoRun->addItem("Single 5 hrs",  300);
    cbAutoRun->addItem("Every  1 mins",  -1);
    cbAutoRun->addItem("Every 30 mins", -30);
    cbAutoRun->addItem("Every 60 mins", -60);
    cbAutoRun->addItem("Every 2 hrs",  -120);
    cbAutoRun->addItem("Every 3 hrs",  -180);
    cbAutoRun->addItem("Every 5 hrs",  -300);
    cbAutoRun->setEnabled(false);

    cbDataFormat = new QComboBox(this);
    cbDataFormat->addItem("Everything", DataFormat::ALL);
    cbDataFormat->addItem("1 trace", DataFormat::OneTrace);
    cbDataFormat->addItem("No trace", DataFormat::NoTrace);
    cbDataFormat->addItem("Minimum", DataFormat::Minimum);
    cbDataFormat->addItem("Min + fineTimestamp", DataFormat::MiniWithFineTime);
    cbDataFormat->setCurrentIndex(3);
    cbDataFormat->setEnabled(false);

    bnStartACQ = new QPushButton("Start ACQ", this);
    bnStartACQ->setEnabled(false);
    //connect(bnStartACQ, &QPushButton::clicked, this, &MainWindow::StartACQ);
    connect(bnStartACQ, &QPushButton::clicked, this, &MainWindow::AutoRun);
    
    bnStopACQ = new QPushButton("Stop ACQ", this);
    bnStopACQ->setEnabled(false);
    connect(bnStopACQ, &QPushButton::clicked, this, [=](){

      LogMsg("@@@@@@@@@ Stop ACQ Button Pressed.");
      ACQStopButtonPressed = true;
      needManualComment = true;
      runTimer->stop();
      disconnect(runTimer, &QTimer::timeout, nullptr, nullptr);
      StopACQ();

      if( !isACQRunning ){
        bnStartACQ->setEnabled(true);
        bnStopACQ->setEnabled(false);
        bnComment->setEnabled(false);
        bnOpenScope->setEnabled(true);
        chkSaveRun->setEnabled(true);
        cbDataFormat->setEnabled(true);
        if(chkSaveRun->isChecked() ) cbAutoRun->setEnabled(true);
        bnCloseDigitizers->setEnabled(true); // run stopped by hand: chain is done
        if( digiSetting ) digiSetting->EnableControl();
      }

    });

    QLabel * lbRunComment = new QLabel("Run Comment : ", this);
    lbRunComment->setAlignment(Qt::AlignRight | Qt::AlignCenter);
    leRunComment = new QLineEdit(this);
    leRunComment->setReadOnly(true);
    leRunComment->setStyleSheet("background-color: #F3F3F3;");

    bnComment = new QPushButton("Append Comment", this);
    connect(bnComment, &QPushButton::clicked, this, &MainWindow::AppendComment);
    bnComment->setEnabled(false);
    
    layout2->addWidget(lbRawDataPath, 0, 0);
    layout2->addWidget(leRawDataPath, 0, 1, 1, 5);
    layout2->addWidget(bnOpenScalar, 0, 6);

    layout2->addWidget(lbRunID,       1, 0);
    layout2->addWidget(leRunID,       1, 1);
    layout2->addWidget(chkSaveRun,    1, 2);
    layout2->addWidget(cbAutoRun,     1, 3);
    layout2->addWidget(cbDataFormat,  1, 4);
    layout2->addWidget(bnStartACQ,    1, 5);
    layout2->addWidget(bnStopACQ,     1, 6);

    layout2->addWidget(lbRunComment, 2, 0);
    layout2->addWidget(leRunComment,   2, 1, 1, 5);
    layout2->addWidget(bnComment, 2, 6);

    layout2->setColumnStretch(0, 1);
    layout2->setColumnStretch(1, 1);
    layout2->setColumnStretch(2, 1);
    layout2->setColumnStretch(3, 1);
    layout2->setColumnStretch(4, 1);
    layout2->setColumnStretch(5, 3);
    layout2->setColumnStretch(6, 3);

  }

  layoutMain->addStretch();

  {//===================== Log Msg
    QGroupBox * box3 = new QGroupBox("Log Message", mainLayoutWidget);
    layoutMain->addWidget(box3);
    layoutMain->setStretchFactor(box3, 1);

    QVBoxLayout * layout3 = new QVBoxLayout(box3);

    logInfo = new QPlainTextEdit(this);
    logInfo->setReadOnly(true);
    QFont font; 
    font.setFamily("Courier New");
    logInfo->setFont(font);

    layout3->addWidget(logInfo);

  }
  
  LogMsg("<font style=\"color: blue;\"><b>Welcome to SOLARIS DAQ.</b></font>");

  /// Every setting change on any board is logged as old -> new. P36, master:13455f8.
  ///
  /// Set on Digitizer2Gen because that is where a STANDALONE write happens. In broker mode this
  /// process does not write the board at all, so DigiManager reports the RPC answer into the same
  /// logger via Digitizer2Gen::ReportSettingChange -- one consumer, both modes, and the entry
  /// always describes what the board was actually told.
  ///
  /// Through invokeMethod so a write from another thread still logs on the GUI thread; from the
  /// GUI thread it runs at once (AutoConnection).
  Digitizer2Gen::changeLogger = [this](unsigned int sn, const std::string & title, const std::vector<SettingChange> & changes){
    QMetaObject::invokeMethod(this, [this, sn, t = QString::fromStdString(title), changes](){
      LogSettingChanges(sn, t, changes);
    }, Qt::AutoConnection);
  };

  if( LoadProgramSettings() ){
    LoadExpNameSh();
    // In broker mode, auto-connect if broker is available
    if( useBrokerMode ){
      /// see the guard in OpenDigitizers(): the version probes are for the button, not for startup
      autoOpenFromCtor = true;
      OpenDigitizers();
      autoOpenFromCtor = false;
    }
  }

}

MainWindow::~MainWindow(){

  printf("- %s\n", __func__);

  LogMsg("Closing SOLARIS DAQ.");

  /// The log has been appended and flushed to expDataPath/Logs/ all session (P36). It used to be
  /// written ONCE here, from the widget's text: a crash, a kill or a power loss took the whole
  /// session's record with it, which is precisely the evidence a setting change is for.
  /// logInfo is a child widget and still alive at this point, so logging works up to here.
  Digitizer2Gen::changeLogger = nullptr;
  CloseLogFile();

  printf("-------- remove %s\n", DAQLockFile);
  remove(DAQLockFile);

  printf("-------- delete single spectra\n");
  if( singleHistograms ){
    delete singleHistograms;
    singleHistograms = nullptr;
  }

  printf("-------- delete analyzer\n");
  if( analyzer ){
    delete analyzer;
    analyzer = nullptr;
  }

  printf("-------- delete Solaris panel\n");
  if( solarisSetting ) {
    delete solarisSetting;
    solarisSetting = nullptr;
  }
  printf("-------- delete scope\n");
  if( scope ) {
    delete scope;
    scope = nullptr;
  } 
  printf("-------- delete digiSetting\n");
  if( digiSetting  ) {
    delete digiSetting;
    digiSetting = nullptr;
  }

  printf("-------- close digitizers\n");
  if( digiManager ){
    if( isACQRunning ) StopACQ();
  }
  CloseDigitizers(!useBrokerMode); // In broker mode, keep remote digitizers open when GUI exits

  printf("-------- delete scalar Thread\n");
  if( scalarThread->isRunning()){
    scalarThread->Stop();
    scalarThread->wait();
  }
  CleanUpScalar();
  delete scalarThread;
  
  printf("-------- delete influx\n");
  if( influx != NULL ) {    
    influx->ClearDataPointsBuffer();
    influx->AddDataPoint("ProgramStart value=0");
    influx->WriteData(DatabaseName.toStdString());
    delete influx;
  }

  printf("-------- delete elog template\n");
  if( elogTemplate ){
    delete elogTemplate;
    elogTemplate = nullptr;
  }

  printf("--- end of %s\n", __func__);

}

//*################################################################ 
//*################################################################ ACQ control 
int MainWindow::StartACQ(){

  ACQStopButtonPressed = false;
  /// A run must never be blamed for the previous run's drain failure. StopACQ() clears this before
  /// recomputing too, so each run is guarded twice: at the stop that records it and at the start
  /// that forgets it (master's pair, 9cbd0ae).
  drainWarning.clear();

  //=============== free space on the raw-data disk: a saving run needs at least MinFreeSpaceGB
  /// Checked FIRST, so a refused start burns no run number and asks for no comment. A run that
  /// fills the disk does not stop: every hit after the failed write is dropped (DAQ-log warning
  /// only), so refusing to start is the actual guard. Ported from master:223ccaf 2026-11-06;
  /// replaces the warn-only check that used to sit after the run-number increment.
  if( chkSaveRun->isChecked() ){
    /// QStorageInfo is invalid for a path that does not exist yet; the nearest existing parent is
    /// on the same filesystem.
    QString probe = QDir::cleanPath(rawDataPath);
    while( !probe.isEmpty() && !QFileInfo::exists(probe) ){
      const QString up = QFileInfo(probe).path();
      if( up == probe ) break;
      probe = up;
    }
    /// The volume that holds rawDataPath, NOT the system disk: QStorageInfo resolves the path
    /// (following symlinks) to the mount it is on. bytesAvailable() is what this user can write,
    /// i.e. without the root-reserved blocks.
    QStorageInfo storage(probe);
    if( probe.isEmpty() || !storage.isValid() ){
      LogMsg("<font style=\"color: red;\">Cannot check free space for the raw-data path <b>" + rawDataPath +
             "</b>. Run not started.</font>");
      QMessageBox box(QMessageBox::Critical, "Run not started",
                      "Cannot determine the free space of the disk for the raw data.\n\n"
                      "Raw-data path: " + rawDataPath + "\n\n"
                      "The run was not started.", QMessageBox::Ok, this);
      box.setWindowFlag(Qt::WindowCloseButtonHint, false);
      box.exec();
      return 0;
    }
    const double availGB = storage.bytesAvailable() / 1024. / 1024. / 1024.;
    if( availGB < MinFreeSpaceGB ){
      LogMsg("<font style=\"color: red;\"><b>Only " + QString::number(availGB, 'f', 1) +
             " GB free on the raw-data disk (" + storage.rootPath() + "), at least " +
             QString::number(MinFreeSpaceGB, 'f', 0) + " GB is required. Run not started.</b></font>");
      /// Modal, closed only by OK: a refused start must not go unnoticed in the log panel.
      QMessageBox box(QMessageBox::Critical, "Run not started: raw-data disk almost full",
                      "Only " + QString::number(availGB, 'f', 1) + " GB free on the disk for the raw data.\n"
                      "At least " + QString::number(MinFreeSpaceGB, 'f', 0) + " GB is required to start a run.\n\n"
                      "Raw-data path: " + rawDataPath + "\n"
                      "Disk: " + storage.rootPath() + " (" + QString::fromLocal8Bit(storage.device()) + ")\n\n"
                      "Free some space on that disk, or change the raw-data path, then start again.",
                      QMessageBox::Ok, this);
      box.setWindowFlag(Qt::WindowCloseButtonHint, false);   // no title-bar X: answer with OK
      box.exec();
      return 0;
    }
    LogMsg("Free space on raw-data disk: " + QString::number(availGB, 'f', 1) + " GB.");
  }

  if( chkSaveRun->isChecked() ){
    runID ++;
    leRunID->setText(QString::number(runID));

    runIDStr = QString::number(runID).rightJustified(3, '0');
    LogMsg("=========================== Start <b><font style=\"color : red;\">Run-" + runIDStr + "</font></b>");

    if( needManualComment  ){
      QDialog * dOpen = new QDialog(this);
      dOpen->setWindowTitle("Start Run Comment");
      dOpen->setWindowFlags(Qt::Dialog | Qt::WindowTitleHint | Qt::CustomizeWindowHint);
      dOpen->setMinimumWidth(600);
      connect(dOpen, &QDialog::finished, dOpen, &QDialog::deleteLater);

      QGridLayout * vlayout = new QGridLayout(dOpen);
      QLabel *label = new QLabel("Enter Run comment for <font style=\"color : red;\">Run-" +  runIDStr + "</font> : ", dOpen);
      QLineEdit *lineEdit = new QLineEdit(dOpen);
      QPushButton *button1 = new QPushButton("OK", dOpen);
      QPushButton *button2 = new QPushButton("Cancel", dOpen);

      vlayout->addWidget(label, 0, 0, 1, 2);
      vlayout->addWidget(lineEdit, 1, 0, 1, 2);
      vlayout->addWidget(button1, 2, 0);
      vlayout->addWidget(button2, 2, 1);

      connect(button1, &QPushButton::clicked, dOpen, &QDialog::accept);
      connect(button2, &QPushButton::clicked, dOpen, &QDialog::reject);
      int result = dOpen->exec();

      if(result == QDialog::Accepted ){
        startComment = lineEdit->text();
        if( startComment == "") startComment = "No commet was typed.";
        startComment = "Start Comment: " + startComment;
      }else{
        LogMsg("Start Run aborted. ");
        runID --;
        leRunID->setText(QString::number(runID));
        return 0 ;
      }

      if( cbAutoRun -> currentData().toInt() != 0 ){
        startComment = startComment +  ". AutoRun for " + cbAutoRun->currentText();
      }

      leRunComment->setText(startComment);

    }else{
      //==========TODO auto run comment
      startComment = "AutoRun for " + cbAutoRun->currentText();
      leRunComment->setText(startComment);
    }  

  }else{
    LogMsg("=========================== Start no-save Run");
  }

  //============================= start digitizer
  int dataFormatID = cbDataFormat->currentData().toInt();

  for( int i = nDigi-1 ; i >= 0; i --){
    if( digiManager->IsDummy(i) ) continue;

    oldAcceptedTimeNs[i] = 0;   // first scalar tick of the run only takes the baseline
    for( int ch = 0; ch < std::min((int) digiManager->GetNChannels(i), (int) MaxNumberOfChannel); ch ++) {
      oldTimeStamp[i][ch] = 0;
      lastTrgRate[i][ch] = 0;
      lastAcceptRate[i][ch] = 0;
      oldAcceptedCount[i][ch] = 0;
    }

    if( !useBrokerMode ){
      // Standalone: set format and wave saving before starting.
      /// Grouped (P36) so a WaveSaving that the run overrides is logged WITH THE REASON -- a
      /// setting the panel changed and the data format then overwrote used to look like the
      /// operator's own write. The group reports nothing when it changes nothing.
      Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(i), "Start Run : WaveSaving from the data format");
      digiManager->WriteValue(i, PHA::CH::WaveSaving,
        (dataFormatID == DataFormat::ALL || dataFormatID == DataFormat::OneTrace) ? "Always" : "OnRequest", -1);
    }

    QString outFileName;
    if( chkSaveRun->isChecked() ){

      QString runFolder = rawDataPath + "/";
      if( isSaveSubFolder ) {
        runFolder += "run" + runIDStr + "/";
        CreateFolder(runFolder, "for " + runIDStr);
      }
      runFolderPath = runFolder; /// kept for <FilePath> of the elog template

      //Save setting to raw data with run ID
      QString fileSetting = runFolder + expName + "_" + runIDStr + "XSetting_" + QString::number(digiManager->GetSerialNumber(i)) + ".dat";
      outFileName = runFolder + expName + "_"
                  + runIDStr + "_"
                  + QString::number(i).rightJustified(2, '0') + "_"
                  + QString::number(digiManager->GetSerialNumber(i));

      digiManager->SaveSettings(i, fileSetting.toStdString());
      qDebug() << outFileName;
    }

    digiManager->StartACQ(i, dataFormatID, chkSaveRun->isChecked(), outFileName.toStdString());
  }


  if( singleHistograms ) singleHistograms->startTimer();

  if(chkSaveRun->isChecked() ){
    runStartDateTime = QDateTime::currentDateTime();
    runStopDateTime  = QDateTime(); /// invalidate, so <StopTime> is empty and not the previous run's
    QString startTimeStr = runStartDateTime.toString("yyyy.MM.dd hh:mm:ss");
    LogMsg("<font style=\"color : blue;\"> All Digitizers started. </font>");
    // ============ elog
    QString subject, category;
    QString elogMsg = BuildElogMsg(ElogSection::StartRun, &subject, &category);
    WriteElog(elogMsg, subject, category, runID);
    // ============ update expName.sh
    WriteExpNameSh();

    WriteRunTimeStampDat(true, startTimeStr);
  }

  if( influx ){
    influx->ClearDataPointsBuffer();
    if( chkSaveRun->isChecked() ){
      /// on a copy, QString::replace() edits in place and startComment is reused by the stop-run elog
      influx->AddDataPoint(RunIDLine(true, runID, expName, startComment));
    }
    influx->AddDataPoint("StartStop value=1");
    influx->WriteData(DatabaseName.toStdString());
  }

  if( !scalar->isVisible() ) {
    scalar->show();
    RepositionScalar();
    if( !scalarThread->isRunning() ) scalarThread->start();
  }
  isACQRunning = true;
  lbScalarACQStatus->setText("<font style=\"color: green;\"><b>ACQ On</b></font>");
  UpdateScalar(); // immediate first update
  //scalarThread->start();
  scalarOutputInflux = true;

  return 1;

}

void MainWindow::StopACQ(){

  if( !isACQRunning ) return;

  if( chkSaveRun->isChecked() ){
    //============ stop comment
    if( needManualComment ){
      QDialog * dOpen = new QDialog(this);
      dOpen->setWindowTitle("Stop Run Comment");
      dOpen->setWindowFlags(Qt::Dialog | Qt::WindowTitleHint | Qt::CustomizeWindowHint);
      dOpen->setMinimumWidth(600);
      connect(dOpen, &QDialog::finished, dOpen, &QDialog::deleteLater);

      QGridLayout * vlayout = new QGridLayout(dOpen);
      QLabel *label = new QLabel("Enter Run comment for ending <font style=\"color : red;\">Run-" +  runIDStr + "</font> : ", dOpen);
      QLineEdit *lineEdit = new QLineEdit(dOpen);
      QPushButton *button1 = new QPushButton("OK", dOpen);
      QPushButton *button2 = new QPushButton("Cancel", dOpen);

      vlayout->addWidget(label, 0, 0, 1, 2);
      vlayout->addWidget(lineEdit, 1, 0, 1, 2);
      vlayout->addWidget(button1, 2, 0);
      vlayout->addWidget(button2, 2, 1);

      connect(button1, &QPushButton::clicked, dOpen, &QDialog::accept);
      connect(button2, &QPushButton::clicked, dOpen, &QDialog::reject);
      int result = dOpen->exec();

      if(result == QDialog::Accepted ){
        stopComment = lineEdit->text();
        if( stopComment == "") stopComment = "No commet was typed.";
        stopComment = "Stop Comment: " + stopComment;
        leRunComment->setText(stopComment);
      }else{
        LogMsg("Cancel Run aborted. ");
        return;
      }
    }else{
      stopComment = "End of AutoRun for " + cbAutoRun->currentText();
      leRunComment->setText(stopComment);
    }
  }

  if ( singleHistograms ) singleHistograms->stopTimer();

  //=============== Stop digitizer
  /// Serial numbers of the boards whose read thread was still draining at the cap. Collected here,
  /// the only place the fact exists, because the loss has to land in the run record below and not
  /// only in this session's log panel (master:9cbd0ae).
  QStringList drainFailedSN;
  for( int i = nDigi - 1; i >= 0; i--){
    if( digiManager->IsDummy(i) ) continue;
    std::string missed;
    digiManager->StopACQ(i, &missed);
    if( !missed.empty() ) drainFailedSN << QString::fromStdString(missed); // broker mode: already "/"-joined
    if( !useBrokerMode ){
      Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(i), "Stop Run : WaveSaving back to OnRequest");
      digiManager->WriteValue(i, PHA::CH::WaveSaving, "OnRequest", -1);
    }
  }

  drainWarning.clear();
  if( chkSaveRun->isChecked() && !drainFailedSN.isEmpty() ){
    const bool many = drainFailedSN.size() > 1;
    drainWarning = "INCOMPLETE DATA: digi-" + drainFailedSN.join("/")
                 + " had not finished draining " + QString::number(DrainTimeoutMs / 1000)
                 + " s after the stop command; the tail of "
                 + (many ? "those files is" : "that file is") + " unverified.";
    /// Folded into stopComment because that is what carries text out of here: the elog's
    /// <StopComment>/<RunComment> (and its built-in fallback), both RunTimeStamp files, and the
    /// influx run line. leRunComment shows it in the window for the next run to be seen.
    stopComment += " [" + drainWarning + "]";
    leRunComment->setText(stopComment);
  }

  isACQRunning = false;
  lbScalarACQStatus->setText("<font style=\"color: red;\"><b>ACQ Off</b></font>");

  runStopDateTime = QDateTime::currentDateTime();
  QString stopTimeStr = runStopDateTime.toString("yyyy.MM.dd hh:mm:ss");
  scalarOutputInflux = false;

  if( chkSaveRun->isChecked() ){
    LogMsg("===========================  <b><font style=\"color : red;\">Run-" + runIDStr + "</font></b> stopped.");
    LogMsg("<font style=\"color : blue;\">Please wait for collecting all remaining data.</font>");
    WriteRunTimeStampDat(false, stopTimeStr);
    /// the elog entry is posted further down, after the files are closed, so that the
    /// file size and the file count it reports are the final ones.
  }else{
    LogMsg("===========================  no-Save Run stopped.");
  }

  if( influx ){
    influx->ClearDataPointsBuffer();
    if( chkSaveRun->isChecked() ){
      /// on a copy: QString::replace() edits in place, and stopComment is still needed by the elog below
      influx->AddDataPoint(RunIDLine(false, runID, expName, stopComment));
    }
    influx->AddDataPoint("StartStop value=0");
    influx->WriteData(DatabaseName.toStdString());
  }

  /// No readDataThread join or CloseOutFile() here as on master: DigiManager::StopACQ() owns the
  /// read threads and closes the out file. Dummies are skipped, which is master's fix for the
  /// segfault on every run that had an unreachable IP.
  if( chkSaveRun->isChecked() ){
    for( int i = nDigi -1; i >=0; i--){
      if( digiManager->IsDummy(i) ) continue;
      LogMsg("Digi-" + QString::number(digiManager->GetSerialNumber(i)) + " is done collecting all data.");
    }
  }

  // ============= elog. here, not at the "Run stopped" message above, so that
  //                <TotalFileSize>, <NumberOfFile> and <Bd:FileSize> are final.
  if( chkSaveRun->isChecked() ){
    /// The run record is closed with the same final information the elog gets, and by the same
    /// token: nothing may be appended between the two files' rows and this point.
    CloseRunTimeStampRow(drainWarning);
    AppendElog(BuildElogMsg(ElogSection::StopRun), chromeWindowID);
  }

  if( chkSaveRun->isChecked() ){
    LogMsg("Run " + programPath + "/scripts/endRunScript.sh" );
    QProcess::startDetached(programPath + "/scripts/endRunScript.sh");
  }
  
  LogMsg("<b><font style=\"color : green;\">SOLARIS DAQ is ready for next run.</font></b>");

}

void MainWindow::AutoRun(){

  if( chkSaveRun->isChecked() == false){
    if( StartACQ() ){  
      bnStartACQ->setEnabled(false);
      bnStopACQ->setEnabled(true);
      bnComment->setEnabled(false);
      bnOpenScope->setEnabled(false);
      chkSaveRun->setEnabled(false);
      cbAutoRun->setEnabled(false);
      cbDataFormat->setEnabled(false);
      /// Close Digitizers frees digi[]; the auto-run timer would then StartACQ() on freed
      /// boards. Reachable only when no run chain is live, so gate it here and re-enable
      /// where the chain ends (Stop handler and the single-timed-run gap below).
      /// Ported from master:9cbd0ae audit #5, 2026-11-06.
      bnCloseDigitizers->setEnabled(false);
      if( digiSetting ) digiSetting->EnableControl();
    }
    return;
  }

  needManualComment = true;
  int isRun = 0;
  ///=========== always disconnect previous timer connection first
  disconnect(runTimer,  &QTimer::timeout, nullptr, nullptr);

  ///=========== infinite single run
  if( cbAutoRun->currentData().toInt() == 0 ){
    isRun = StartACQ();
  }else{
    isRun = StartACQ();
    connect(runTimer, &QTimer::timeout, this, [=](){
      StopACQ();
      if( cbAutoRun->currentData().toInt() > 0 ) {
        bnStartACQ->setEnabled(true);
        bnStopACQ->setEnabled(false);
        bnComment->setEnabled(false);
        bnOpenScope->setEnabled(true);
        chkSaveRun->setEnabled(true);
        cbAutoRun->setEnabled(true);
        cbDataFormat->setEnabled(true);
        bnCloseDigitizers->setEnabled(true); // timed-run chain is done
        if( digiSetting ) digiSetting->EnableControl();
      }else{
        LogMsg("Wait for 10 sec for next Run....");
        runTimer->stop();
        QTimer::singleShot(10000, this, [=](){
          if( ACQStopButtonPressed ) {
            ACQStopButtonPressed = false;
            return;
          }
          StartACQ();
          runTimer->start(abs(cbAutoRun->currentData().toInt()) * 60 * 1000);
        });
      }
    });
  }

  if( isRun == 0 ) return;

  /// Save-mode run chain is live (timed or interval): Close Digitizers must not free the
  /// boards under the timer's next StartACQ(). See the note in the non-save branch above.
  bnCloseDigitizers->setEnabled(false);

  int timeMiliSec = cbAutoRun->currentData().toInt() * 60 * 1000;

  ///=========== single timed run
  if( cbAutoRun->currentData().toInt() > 0 ){
    runTimer->setSingleShot(true);
    runTimer->start(timeMiliSec);
    needManualComment = false;
  }

  ///=========== infinite timed run
  if( cbAutoRun->currentData().toInt() < 0 ){
    runTimer->setSingleShot(false);
    runTimer->start(abs(timeMiliSec));
    needManualComment = false;
  }

  bnStartACQ->setEnabled(false);
  bnStopACQ->setEnabled(true);
  if(chkSaveRun->isChecked()) bnComment->setEnabled(true);
  bnOpenScope->setEnabled(false);
  chkSaveRun->setEnabled(false);
  cbDataFormat->setEnabled(false);
  cbAutoRun->setEnabled(false);
  if( digiSetting ) digiSetting->EnableControl();

}

//*###################################################################### 
//*###################################################################### open and close digitizer
void MainWindow::OpenDigitizers(){

  /// master logs these two here, and for the button that is exactly right. On THIS branch the
  /// constructor ALSO calls OpenDigitizers() directly when a broker is detected
  /// (`mainwindow.cpp:378`), and by then LoadProgramSettings() has already run SetupInflux() and
  /// SetupElog() (`:2182-2183`, `:2187-2188`) -- so on the auto-startup path LogInfluxVersion() is
  /// a pure DUPLICATE (SetupInflux already logged the identical InfluxVersionText string) and
  /// LogElogVersion() would add up to ~5 s of blocking before the window is ever shown.
  /// So: master's behaviour for the button, suppressed for the ctor. Deviation recorded in
  /// update_from_master.md 2ac.
  if( !autoOpenFromCtor ){
    LogInfluxVersion();
    LogElogVersion();
  }

  DigiManager::Mode mode = useBrokerMode ? DigiManager::Mode::Broker : DigiManager::Mode::Standalone;
  digiManager = new DigiManager(mode);

  // Forward log messages from DigiManager to GUI
  digiManager->onLogMessage = [this](const std::string& msg){
    QMetaObject::invokeMethod(this, [this, msg](){
      LogMsg(QString::fromStdString(msg));
    }, Qt::QueuedConnection);
  };

  // A parameter was written on the server by ANY client (the other GUI, the CLI, an agent).
  // Apply it to the local cache on the GUI thread -- the dummy's Reg strings are unlocked, so
  // this MUST NOT run on the subscription thread -- then repaint the affected panel widgets.
  digiManager->onParamChanged = [this](int iDigi, const std::string& path, const std::string& value){
    QString p = QString::fromStdString(path), v = QString::fromStdString(value);
    QMetaObject::invokeMethod(this, [this, iDigi, p, v](){
      if( digiManager ) digiManager->ApplyParamToCache(iDigi, p.toStdString(), v.toStdString());
      if( digiSetting ) digiSetting->ParamChanged(iDigi, p, v);
    }, Qt::QueuedConnection);
  };

  // Bulk server-side changes (Reset, LoadSettings) cannot be listed parameter by parameter.
  // Re-fetch the whole cache for that board. Queued, and coalesced through a per-board flag,
  // because the refetch is a blocking REQ/REP round trip and the dump is ~100k values.
  digiManager->onStatusChange = [this](StatusEvent event, int iDigi){
    if( event != EVT_SETTINGS_DIRTY ) return;
    if( iDigi < 0 || iDigi >= (int)MaxNumberOfDigitizer ) return;
    if( settingsDirty.exchange(1u << iDigi, std::memory_order_relaxed) & (1u << iDigi) ) return;
    QMetaObject::invokeMethod(this, [this, iDigi](){
      settingsDirty.fetch_and(~(1u << iDigi), std::memory_order_relaxed);
      if( !digiManager ) return;
      LogMsg("<font style=\"color:magenta;\">Digitizer-" + QString::number(digiManager->GetSerialNumber(iDigi)) +
             ": settings changed on the broker, re-fetching...</font>");
      digiManager->ReadAllSettings(iDigi);
      /// UpdatePanelFromMemory() repaints the board's tab from the cache we just refilled;
      /// UpdateOtherPanels() (scope/SOLARIS panels) is a separate, still-wanted refresh.
      if( digiSetting && digiSetting->isVisible() ) digiSetting->UpdatePanelFromMemory();
      if( digiSetting ) emit digiSetting->UpdateOtherPanels();
    }, Qt::QueuedConnection);
  };

  nDigiConnected = 0;
  /// Boards whose setting file turns out to differ from the board. Collected while the boards are
  /// opened -- where the cache is known to equal the board -- and asked about ONCE, below, before any
  /// panel is built. Neither mode writes a setting file to a board on its own initiative any more.
  std::vector<SettingsRestore> pendingRestore;

  /// Check path exists. Common to both modes now: the broker mode's diff reads this folder too, and
  /// an "Update setting file" answer has to put the .bak somewhere.
  QDir dir(expDataPath + "/Settings/");
  if( !dir.exists() ) dir.mkpath(".");

  /// Compare one connected board with the setting file it used to be loaded from blindly, and record
  /// it as pending when they differ. ONE body for both modes: what the diff reads is settings memory,
  /// and in standalone that is the board's own read, in broker mode the dummy that
  /// DigiManager::ReadAllSettings() filled from the daemon's dump. Both are the board as of opening.
  auto checkSettingFile = [&](int idx){
    const std::string fw = digiManager->GetFPGAType(idx);
    /// substr(4) on a firmware string shorter than that threw std::out_of_range. It cannot happen for
    /// a board that answered ("DPP_PHA"), and this runs only for a connected one -- but the cost of
    /// not assuming is one ternary, and the cost of being wrong is an exception out of OpenDigitizers.
    const QString dpp = fw.size() > 4 ? QString::fromStdString(fw.substr(4)) : QString::fromStdString(fw);
    const QString settingFile = expDataPath + "/Settings/setting_"
                              + QString::number(digiManager->GetSerialNumber(idx)) + "_" + dpp + ".dat";

    std::vector<Digitizer2Gen::SettingLine> lines;
    if( !Digitizer2Gen::ReadSettingsFile(settingFile.toStdString().c_str(), lines) ){
      LogMsg("No setting file <b>" + settingFile + "</b>; the board keeps its settings.");
      digiManager->SetSettingFileName(idx, "");
      return;
    }
    /// The name is remembered whether or not it differs, exactly as before: this is the file the
    /// panel's Save button and the next run record will point at.
    digiManager->SetSettingFileName(idx, settingFile.toStdString());

    std::vector<Digitizer2Gen::SettingDiff> diffs = digiManager->DiffWithSettings(idx, lines);
    if( diffs.empty() ){
      LogMsg("Setting file <b>" + settingFile + "</b> matches the board.");
      return;
    }
    LogMsg("Setting file <b>" + settingFile + "</b> differs from the board in "
           + QString::number(diffs.size()) + " setting(s).");
    pendingRestore.push_back({ idx, settingFile, std::move(lines), std::move(diffs) });
  };

  if( useBrokerMode ){
    //===== Broker mode: connect and sync existing digitizers
    std::string cmdEP = "tcp://" + brokerIP.toStdString() + ":" + std::to_string(brokerCmdPort);
    std::string pubEP = "tcp://" + brokerIP.toStdString() + ":" + std::to_string(brokerPubPort);
    LogMsg("<font style=\"color:blue;\">Connecting to broker at " + brokerIP + "...</font>");

    if( digiManager->Connect(cmdEP, pubEP) != 0 ){
      LogMsg("<font style=\"color:red;\">Failed to connect to broker.</font>");
      delete digiManager;
      digiManager = nullptr;
      return;
    }

    nDigi = digiManager->GetNumDigitizers();
    LogMsg("Broker has " + QString::number(nDigi) + " digitizer(s) already open.");

    // If broker has no digitizers, open from IP list
    if( nDigi == 0 && !IPList.isEmpty() ){
      LogMsg("Opening digitizers from IP list...");
      for( int i = 0; i < IPList.size(); i++ ){
        int idx = digiManager->OpenDigitizer(("dig2://" + IPList[i]).toStdString());
        if( idx >= 0 ){
          LogMsg("Opened digitizer via broker: " + IPList[i]);
        } else {
          LogMsg("<font style=\"color:red;\">Failed to open " + IPList[i] + " via broker.</font>");
        }
      }
    }

    nDigi = digiManager->GetNumDigitizers();
    for( int i = 0; i < nDigi; i++ ){
      if( digiManager->IsDigiConnected(i) ){
        nDigiConnected++;
        LogMsg("Digi-" + QString::number(digiManager->GetSerialNumber(i))
               + " (" + QString::fromStdString(digiManager->GetModelName(i)) + ") connected via broker.");
        if( maxNumChannelAcrossDigitizer < digiManager->GetNChannels(i) )
          maxNumChannelAcrossDigitizer = digiManager->GetNChannels(i);

        // Sync all settings from broker to local cache
        LogMsg("Syncing settings for Digi-" + QString::number(digiManager->GetSerialNumber(i)) + "...");
        digiManager->ReadAllSettings(i);
        LogMsg("Done.");
        /// Broker mode never loaded a setting file at opening at all -- the board simply kept whatever
        /// it had, and an operator who expected yesterday's settings got a silent no. Now it asks,
        /// the same question standalone asks.
        checkSettingFile(i);
      }
      int nCh = std::min((int) digiManager->GetNChannels(i), (int) MaxNumberOfChannel);
      oldAcceptedTimeNs[i] = 0;
      for( int ch = 0; ch < nCh; ch++) {
        oldTimeStamp[i][ch] = 0;
        oldSavedCount[i][ch] = 0;
        oldAcceptedCount[i][ch] = 0;
      }
    }

  } else {
    //===== Standalone mode
    LogMsg("<font style=\"color:blue;\">Opening " + QString::number(nDigi) + " Digitizers..... </font>");

    for( int i = 0; i < nDigi; i++){
      LogMsg("IP : " + IPList[i] + " | " + QString::number(i+1) + "/" + QString::number(nDigi));

      int idx = digiManager->OpenDigitizer(("dig2://" + IPList[i]).toStdString());

      if( digiManager->IsDigiConnected(idx) ){
        LogMsg("Opened digitizer : <font style=\"color:red;\">" + QString::number(digiManager->GetSerialNumber(idx)) + "</font>");

        //*------ setting_<SN>_<DPP>.dat: COMPARE, write nothing yet.
        /// This used to be LoadSettings() -- the whole file, every read/write line, pushed at the
        /// board before the operator had seen anything. LOAD-SILENT (f3f968c) had made that answer
        /// honest about whether the board was touched at all; the question of whether it SHOULD be is
        /// what master:033f4c3 asks, and it is asked here once all the boards are open.
        checkSettingFile(idx);

        nDigiConnected ++;
        if( maxNumChannelAcrossDigitizer < digiManager->GetNChannels(idx)) maxNumChannelAcrossDigitizer = digiManager->GetNChannels(idx);

        int nCh = std::min((int) digiManager->GetNChannels(idx), (int) MaxNumberOfChannel);
        oldAcceptedTimeNs[idx] = 0;
        for( int ch = 0; ch < nCh; ch++) {
          oldTimeStamp[idx][ch] = 0;
          oldSavedCount[idx][ch] = 0;
          oldAcceptedCount[idx][ch] = 0;
        }
      }else{
        LogMsg("Cannot open digitizer. Use a dummy with serial number " + QString::number(i) + " and " + QString::number(digiManager->GetNChannels(i)) + " ch.");
      }
      QCoreApplication::processEvents();
    }
    nDigi = digiManager->GetNumDigitizers();
  }

  /// One dialog for every board whose file differs, BEFORE the panels are built: they should show the
  /// settings the boards end up with, not the ones they were opened with.
  if( !pendingRestore.empty() ) PromptSettingsRestore(pendingRestore);

  if( nDigiConnected > 0 ){
    SetUpScalar();
    bnStartACQ->setEnabled(true);
    bnStopACQ->setEnabled(false);
    bnComment->setEnabled(false);
    bnOpenScope->setEnabled(true);
    chkSaveRun->setEnabled(true);
    if( nDigiConnected == 1 ) {
      bnSyncHelper->setEnabled(false);
    }else{
      bnSyncHelper->setEnabled(true);
    }
    bnOpenDigitizers->setEnabled(false);
    bnOpenDigitizers->setStyleSheet("");
    cbAutoRun->setEnabled(chkSaveRun->isChecked());
    cbDataFormat->setEnabled(true);
    bnOpenScalar->setEnabled(true);

    singleHistograms = new SingleHistograms(digiManager, nDigi, rawDataPath, this);
    bnSingleHistograms->setEnabled(true);

    /// The online analyzer event-builds out of each board's in-process hitRing, which only the
    /// process holding the CAEN connection ever fills. In broker mode that is the daemon: every
    /// GetDigitizer() here hands back a local dummy whose ring stays empty forever. Constructing
    /// the window anyway would look like it worked -- BuildViewList() skips dummies, so it would
    /// open with no boards, no spectra and no error. Say why instead. Run the analysis alongside
    /// the broker, or start the GUI standalone.
    if( digiManager->GetMode() == DigiManager::Mode::Broker ){
      bnAnalyzer->setEnabled(false);
      bnAnalyzer->setToolTip("Online analysis is unavailable in broker mode:\n"
                             "hit data stays in the broker process.");
      LogMsg("Analyzer disabled: no hit data in broker mode.");
    }else{
      analyzer = new Analyzer(digiManager, nDigi, this);
      /// ABI v5: the analysis carries its own InfluxDB client, so what it needs is the
      /// connection SETTINGS, not the host's handle. Null/empty = the checkbox self-disables.
      if( influx ) analyzer->SetInflux(DatabaseIP, DatabaseToken, DatabaseName);
      bnAnalyzer->setEnabled(true);
    }

  }

  bnDigiSettings->setEnabled(true);
  bnCloseDigitizers->setEnabled(true);

  bnProgramSettings->setEnabled(false);
  bnNewExp->setEnabled(false);

  bnSOLSettings->setEnabled(CheckSOLARISpanelOK());

}

/// ------------------------------------------------------- open-time settings restore (master 033f4c3)
/// The dialog that replaces "pour the file into the board at opening". Three answers, per board:
/// restore (file -> board, differing settings only), update the file (board -> file, old kept as .bak),
/// or keep both and change neither.
///
/// Three changes of substance from master, all because of what this branch is:
///
///  o The state is RE-FETCHED before any answer is acted on. The dialog is modal, and in broker mode a
///    second client (solaris-cli, another GUI) can write this board while the operator reads the
///    table; master's one-shot diff would then write a stale value over whatever arrived.
///    DigiManager::ReadAllSettings() costs one bulk read and, in broker mode, re-reads the hardware
///    into the DAEMON's cache as well -- which is what makes "board -> file" mean the board rather
///    than the snapshot taken before the dialog.
///
///  o The writes go through DigiManager::ApplySettingDiffs, not master's raw path write. In broker
///    mode there is no local board to write at all, and standalone this is the one place a write
///    produces its read-back, its refusal reason and its change-log entry (the P36 lesson: report
///    from where the truth is, which for a broker client is the RPC answer).
///
///  o "updated" is only claimed when the file is re-read and re-diffed afterwards. SaveSettings is
///    void in both modes, so a refusal would otherwise be invisible -- the same shape as LOAD-SILENT,
///    in the other direction.
void MainWindow::PromptSettingsRestore(std::vector<SettingsRestore> & pending){

  QDialog dialog(this);
  dialog.setWindowTitle("Setting files differ from the boards");
  dialog.resize(900, 600);
  QVBoxLayout * layout = new QVBoxLayout(&dialog);

  QLabel * info = new QLabel(
      "These boards report settings that differ from their saved setting files.\n"
      "Restore: write only the settings that differ to the board, so the board ends up as in the file.\n"
      "Update setting file: write the board's settings into the file (e.g. the settings were changed\n"
      "but not saved before the program closed). The old file is kept as <file>.bak.\n"
      "Keep: change neither.", &dialog);
  info->setTextFormat(Qt::PlainText);   // "<file>" is not a tag
  layout->addWidget(info);

  std::vector<QCheckBox *> restore;
  int nRows = 0;
  for( const SettingsRestore & r : pending ){
    QCheckBox * cb = new QCheckBox("Digi-" + QString::number(digiManager->GetSerialNumber(r.digi)) + " : " + r.file
                                   + "  (" + QString::number(r.diffs.size()) + " setting(s) differ)", &dialog);
    cb->setChecked(true);
    layout->addWidget(cb);
    restore.push_back(cb);
    nRows += (int) r.diffs.size();
  }

  QTableWidget * table = new QTableWidget(nRows, 4, &dialog);
  table->setHorizontalHeaderLabels({"Board", "Parameter", "Board value", "File value"});
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->verticalHeader()->setVisible(false);
  int row = 0;
  for( const SettingsRestore & r : pending ){
    const QString sn = "Digi-" + QString::number(digiManager->GetSerialNumber(r.digi));
    for( const Digitizer2Gen::SettingDiff & d : r.diffs ){
      table->setItem(row, 0, new QTableWidgetItem(sn));
      table->setItem(row, 1, new QTableWidgetItem(QString::fromStdString(d.para)));
      table->setItem(row, 2, new QTableWidgetItem(QString::fromStdString(d.boardValue)));
      table->setItem(row, 3, new QTableWidgetItem(QString::fromStdString(d.fileValue)));
      row ++;
    }
  }
  table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  layout->addWidget(table);

  QDialogButtonBox * buttons = new QDialogButtonBox(&dialog);
  QPushButton * bnRestore = buttons->addButton("Restore checked boards (file -> board)", QDialogButtonBox::AcceptRole);
  QPushButton * bnUpdate  = buttons->addButton("Update checked setting files (board -> file)", QDialogButtonBox::ActionRole);
  buttons->addButton("Keep both", QDialogButtonBox::RejectRole);
  bnRestore->setDefault(true);
  enum { Keep = 0, Restore = 1, Update = 2 };
  connect(bnRestore, &QPushButton::clicked, &dialog, [&dialog](){ dialog.done(Restore); });
  connect(bnUpdate,  &QPushButton::clicked, &dialog, [&dialog](){ dialog.done(Update); });
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  layout->addWidget(buttons);

  const int choice = dialog.exec();
  if( choice == Keep ){
    LogMsg("Kept the boards' settings and the setting files as they are.");
    return;
  }

  for( size_t k = 0; k < pending.size(); k++ ){
    const SettingsRestore & r = pending[k];
    const QString sn = QString::number(digiManager->GetSerialNumber(r.digi));
    if( !restore[k]->isChecked() ){
      LogMsg("Digi-" + sn + ": " + (choice == Update ? "setting file left as it is." : "kept the board's settings."));
      continue;
    }

    /// Fresh before acting, for the reason in the header: whatever the table showed, the board is what
    /// it is NOW. In broker mode this is a blocking bulk read of ~100k values -- one per board, after
    /// the operator answered, which is the cheapest place it can honestly go.
    digiManager->ReadAllSettings(r.digi);

    if( choice == Update ){
      const QString bak = r.file + ".bak";
      QFile::remove(bak);
      const bool backedUp = QFile::copy(r.file, bak);
      QFile(r.file).setPermissions(QFile(r.file).permissions() | QFileDevice::WriteOwner);  // a read-only file cannot be updated
      digiManager->SaveSettings(r.digi, r.file.toStdString());
      /// Verified, not assumed: re-read what is on disk now and diff it against the board again. An
      /// empty diff is the only evidence that the write happened AND wrote what the board has.
      std::vector<Digitizer2Gen::SettingLine> now;
      const bool matches = Digitizer2Gen::ReadSettingsFile(r.file.toStdString().c_str(), now)
                           && digiManager->DiffWithSettings(r.digi, now).empty();
      if( matches ){
        LogMsg("Digi-" + sn + ": setting file <b>" + r.file + "</b> updated from the board"
               + (backedUp ? " (old file kept as " + bak + ")." : "."));
      }else{
        /// In broker mode this is also the shape of a path the DAEMON cannot see: it writes where it
        /// runs, so an unshared path leaves the local file untouched and the re-read shows the old
        /// contents. Worth saying, because the message otherwise reads like a disk error.
        LogMsg("<font style=\"color: red;\">Digi-" + sn + ": could not update <b>" + r.file + "</b>"
               + (backedUp ? " (the old file is in " + bak + ")" : "")
               + (digiManager->GetMode() == DigiManager::Mode::Broker
                  ? " -- the broker writes that path where IT runs; check it is a shared location.</font>"
                  : ".</font>"));
      }
      continue;
    }

    /// Restore: re-diff first, then write what still differs. A setting someone has meanwhile moved TO
    /// the file's value is not written at all, which is both fewer writes and fewer lies.
    const std::vector<Digitizer2Gen::SettingDiff> now = digiManager->DiffWithSettings(r.digi, r.lines);
    if( now.empty() ){
      LogMsg("Digi-" + sn + ": setting file <b>" + r.file + "</b> needs nothing -- the board already matches it.");
      continue;
    }
    LogMsgNow("Digi-" + sn + ": restoring " + QString::number(now.size()) + " setting(s) from <b>" + r.file + "</b> ...");
    int nWritten = 0;
    const int nFail = digiManager->ApplySettingDiffs(r.digi, now,
                          "Restore settings from " + QFileInfo(r.file).fileName().toStdString(), &nWritten);
    if( nFail == 0 ){
      LogMsg("Digi-" + sn + ": restored, " + QString::number(nWritten) + " setting(s) written.");
    }else{
      LogMsg("<font style=\"color: red;\">Digi-" + sn + ": " + QString::number(nFail) + " of " + QString::number(nWritten)
             + " setting(s) refused by the board (see console).</font>");
    }
  }
}

void MainWindow::CloseDigitizers(bool closeRemote){

  if( digiManager == nullptr ) return;

  if( scope ){
    scope->close();
    delete scope;
    scope = nullptr;
  }

  if(scalar && nDigiConnected > 0 ){
    scalar->close();
    if( scalarThread->isRunning()){
      scalarThread->Stop();
      scalarThread->wait();
    }
    CleanUpScalar();
  }

  if( singleHistograms ){
    singleHistograms->close();
    delete singleHistograms;
    singleHistograms = nullptr;
  }
  /// Before the digitizers go: the Analyzer's builder holds pointers into each board's hitRing, and
  /// its destructor joins both worker threads.
  if( analyzer ){
    analyzer->close();
    delete analyzer;
    analyzer = NULL;
  }

  if( digiSetting ){
    digiSetting->close();
    delete digiSetting;
    digiSetting = nullptr;
  }

  if( solarisSetting ){
    solarisSetting->close();
    delete solarisSetting;
    solarisSetting = nullptr;
  }

  LogMsg("CloseDigitizers: useBrokerMode=" + QString(useBrokerMode ? "true" : "false") + ", closeRemote=" + QString(closeRemote ? "true" : "false"));

  /// The read-thread join and the CloseOutFile() that master does inline here now live in
  /// DigiManager::CloseDigitizer(), which both paths below reach via CloseAll().

  if( !useBrokerMode ){
    // Standalone: save settings and close each digitizer
    for( int i = 0; i < nDigi; i++){
      if( digiManager->IsDummy(i) ) continue;
      if( digiManager->IsDigiConnected(i) ){
        int digiSN = digiManager->GetSerialNumber(i);
        LogMsg("Save digi-"+ QString::number(digiSN) + " Settings to " + programPath + "/tempSettings/");
        digiManager->SaveSettings(i, (programPath + "/tempSettings/Setting_" + QString::number(digiSN)).toStdString());
      }
      LogMsg("Closed Digitizer : " + QString::number(digiManager->GetSerialNumber(i)));
    }
  } else {
    if( closeRemote ){
      // Broker: close remote digitizers on the broker
      for( int i = 0; i < nDigi; i++){
        digiManager->CloseDigitizer(i);
      }
      LogMsg("Closed remote digitizers on broker.");
    } else {
      LogMsg("Disconnecting from broker (digitizers kept open).");
    }
  }

  digiManager->CloseAll();
  delete digiManager;
  digiManager = nullptr;

  /// Closing the digitizers ends any run that was in progress, so the flag must follow. Leaving it
  /// set made StopACQ() believe a run was still live after the boards were gone.
  isACQRunning = false;

  bnSyncHelper->setEnabled(false);
  bnOpenDigitizers->setEnabled(true);
  bnOpenDigitizers->setFocus();
  bnCloseDigitizers->setEnabled(false);
  bnDigiSettings->setEnabled(false);
  bnSOLSettings->setEnabled(false);
  bnStartACQ->setEnabled(false);
  bnStopACQ->setEnabled(false);
  bnComment->setEnabled(false);
  bnOpenScope->setEnabled(false);
  bnOpenScalar->setEnabled(false);
  chkSaveRun->setEnabled(false);
  cbAutoRun->setEnabled(false);
  cbDataFormat->setEnabled(false);
  bnSingleHistograms->setEnabled(false);
  bnAnalyzer->setEnabled(false);

  bnProgramSettings->setEnabled(true);
  bnNewExp->setEnabled(true);

  LogMsg("Closed all digitizers.");

}

void MainWindow::OpenSyncHelper(){
  LogMsg("Open <b>Sync Helper</b>.");

  QDialog dialog(this);
  dialog.setWindowTitle("Sync Helper");
  dialog.setWindowFlags(Qt::Dialog | Qt::WindowTitleHint);

  QVBoxLayout * layout = new QVBoxLayout(&dialog);

  QPushButton * bnNoSync = new QPushButton("No Sync", &dialog);
  QPushButton * bnMethod1 = new QPushButton("Software CLK-OUT --> CLK-IN\n(Master = 1st Digi)", &dialog);

  layout->addWidget( bnNoSync, 1);
  layout->addWidget(bnMethod1, 2);

  bnNoSync->setFixedHeight(40);
  bnMethod1->setFixedHeight(40);

  /// Writes a board's settings as ONE change-log entry, with any that failed named. P36: the
  /// per-write lines this replaced each said "= value|OK.", which is what a change log is for.
  auto WriteSync = [&](unsigned int i, const std::vector<std::pair<Reg, std::string>> & settings){
    Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(i), "Sync Helper");
    for( const auto & kv : settings ) digiManager->WriteValue(i, kv.first, kv.second);
  };

  connect(bnNoSync, &QPushButton::clicked, [&](){
    LogMsg("Sync Helper : <b>No Sync</b>");
    for(unsigned int i = 0; i < nDigi; i++){
      WriteSync(i, { {PHA::DIG::ClockSource, "Internal"},
                     {PHA::DIG::StartSource, "SWcmd"},
                     {PHA::DIG::SyncOutMode, "Disabled"} });
    }

    if( digiSetting ) digiSetting->UpdatePanelFromMemory();

    bnSyncHelper->setText("Sync Helper (No Sync)");

    dialog.accept();
  });

  connect(bnMethod1, &QPushButton::clicked, [&](){
    LogMsg("Sync Helper : <b>Software CLK-OUT --> CLK-IN</b> (master = Digi-"
           + QString::number(digiManager->GetSerialNumber(0)) + ")");
    WriteSync(0, { {PHA::DIG::ClockSource, "Internal"},
                   {PHA::DIG::EnableClockOutFrontPanel, "True"},
                   {PHA::DIG::StartSource, "SWcmd"},
                   {PHA::DIG::SyncOutMode, "Run"} });

    for(unsigned int i = 1; i < nDigi; i++){
      WriteSync(i, { {PHA::DIG::ClockSource, "FPClkIn"},
                     {PHA::DIG::EnableClockOutFrontPanel, "True"},
                     {PHA::DIG::StartSource, "EncodedClkIn"},
                     {PHA::DIG::SyncOutMode, "SyncIn"} });
    }

    if( digiSetting ) digiSetting->UpdatePanelFromMemory();

    bnSyncHelper->setText("Sync Helper (Software)");

    dialog.accept();
  });


  dialog.exec();

}

//*######################################################################
//*###################################################################### Open Scope
void MainWindow::OpenScope(){
  if( digiManager ){
    if( !scope ){
      scope = new Scope(digiManager, nDigi);
      connect(scope, &Scope::CloseWindow, this, [=](){ bnStartACQ->setEnabled(true); });
      //connect(scope, &Scope::UpdateScalar, this, &MainWindow::UpdateScalar);
      connect(scope, &Scope::SendLogMsg, this, &MainWindow::LogMsg);
      connect(scope, &Scope::UpdateOtherPanels, this, [=](){ UpdateAllPanel(0);});
      connect(scope, &Scope::TellACQOnOff, this, [=](const bool onOff){
        if( influx ){
          influx->ClearDataPointsBuffer();
          influx->AddDataPoint(onOff ? "StartStop value=1" : "StartStop value=0");
          influx->WriteData(DatabaseName.toStdString());
        }
        if( onOff){
          lbScalarACQStatus->setText("<font style=\"color: green;\"><b>ACQ On</b></font>");
          if ( singleHistograms ) singleHistograms->startTimer();
        }else{
          lbScalarACQStatus->setText("<font style=\"color: red;\"><b>ACQ Off</b></font>");
          if ( singleHistograms ) singleHistograms->stopTimer();
        }
      });

      if( influx ){
        influx->ClearDataPointsBuffer();
        influx->AddDataPoint("StartStop value=1");
        influx->WriteData(DatabaseName.toStdString());
      }
      if( digiSetting) {
        connect(scope, &Scope::TellSettingsPanelControlOnOff, digiSetting, &DigiSettingsPanel::EnableControl);
        digiSetting->EnableControl();
      }  

      //scope->StartScope();

    }else{
      scope->show();
      if( scope->isVisible() ) scope->activateWindow();
      //scope->StartScope();
      if( digiSetting ) digiSetting->EnableControl();
    }
  }

  bnStartACQ->setEnabled(false);
}

//^###################################################################### Open digitizer setting panel
void MainWindow::OpenDigitizersSettings(){
  LogMsg("Open digitizers Settings Panel");

  if( digiSetting == NULL){
    digiSetting = new DigiSettingsPanel(digiManager, nDigi, expDataPath + "/Settings/");
    connect(digiSetting, &DigiSettingsPanel::SendLogMsg, this, &MainWindow::LogMsg);
    connect(digiSetting, &DigiSettingsPanel::UpdateOtherPanels, this, [=](){ UpdateAllPanel(1);});

  }else{
    digiSetting->show();
    if( digiSetting->isVisible() ) digiSetting->activateWindow();
  }
  digiSetting->UpdatePanelFromMemory();
}

//^###################################################################### Open SOLARIS setting panel
void MainWindow::OpenSOLARISpanel(){
  LogMsg("Open SOLARIS Panel.");
  solarisSetting->show();
  solarisSetting->UpdatePanelFromMemory();
  if( solarisSetting->isVisible() ) solarisSetting->activateWindow();
}

bool MainWindow::CheckSOLARISpanelOK(){

  QFile file(analysisPath + "/working/Mapping.h");
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    LogMsg("Fail to open <b>" + file.fileName() + "</b>. SOLARIS panel disabled.");

    //TODO ----- Create a template of the mapping

    return false;
  }
  LogMsg("Found <b>" + file.fileName() + "</b>. Setting up SOLARIS panel.");
  mapping.clear();
  std::vector<int> singleDigiMap;
  detType.clear();
  detGroupID.clear();
  detMaxID.clear();
  detGroupName.clear();

  bool startRecord = false;
  QTextStream in(&file);
  while (!in.atEnd()) {
    QString line = in.readLine();

    if( line.contains("//^")) continue;
    if( line.contains("// //")) continue;
    if( line.contains("////")) continue;

    if( line.contains("//C=")){ // detType
      int in1 = line.indexOf("{");
      int in2 = line.lastIndexOf("}");
      if( in2 > in1){
        QString subLine = line.mid(in1+1, in2 - in1 -1).trimmed().remove(QRegularExpression("[\"\\\\]"));
        detType = subLine.split(",");
      }else{
        LogMsg("Problem Found for the Mapping.h.");
        return false;
      }
    }
    if( line.contains("//C%")){ // groupName
      int in1 = line.indexOf("{");
      int in2 = line.lastIndexOf("}");
      if( in2 > in1){
        QString subLine = line.mid(in1+1, in2 - in1 -1).trimmed().remove(QRegularExpression("[\"\\\\]"));
        detGroupName = subLine.split(",");
      }else{
        LogMsg("Problem Found for the Mapping.h.");
        return false;
      }
    }
    if( line.contains("//C&")){ //groupID
      int in1 = line.indexOf("{");
      int in2 = line.lastIndexOf("}");
      if( in2 > in1){
        QString subLine = line.mid(in1+1, in2 - in1 -1).trimmed().remove(QRegularExpression("[\"\\\\]"));
        QStringList haha = subLine.split(",");
        for( int i = 0; i < haha.size(); i++) detGroupID.push_back(haha[i].toInt());
      }else{
        LogMsg("Problem Found for the Mapping.h.");
        return false;
    }
      }
    if( line.contains("//C#")){ //detMaxID
      int in1 = line.indexOf("{");
      int in2 = line.lastIndexOf("}");
      if( in2 > in1){
        QString subLine = line.mid(in1+1, in2 - in1 -1).trimmed().remove(QRegularExpression("[\"\\\\]"));
        QStringList haha = subLine.split(",");
        for( int i = 0; i < haha.size(); i++) detMaxID.push_back(haha[i].toInt());
      }else{
        LogMsg("Problem Found for the Mapping.h.");
        return false;
      }
    }
    if( line.contains("//C ") ) {
      startRecord = true;
      singleDigiMap.clear();
      continue;
    }
    if( startRecord && line.contains("//C----")){
      startRecord = false;
      mapping.push_back(singleDigiMap);
      continue;
    }
    if( startRecord ){
      int index = line.lastIndexOf("///");
      if( index != -1 ) {
        line = line.left(index).trimmed();
        if( line.endsWith(",") ){
          line.remove( line.length() -1, 1);
        }
      }
      QStringList list = line.replace(' ', "").split(",");
      for( int i = 0; i < list.size() ; i ++){
        /// Bounded by the hardware maximum. SOLARISpanel indexes fixed [MaxNumberOfChannel]
        /// arrays with this position and passes it to GetSettingValueFromMemory(), so a
        /// Mapping.h listing more channels than a board has would run off the end of both.
        if( (int) singleDigiMap.size() >= MaxNumberOfChannel ){
          LogMsg("<font style=\"color: red;\">Mapping.h: more than "
                 + QString::number(MaxNumberOfChannel) + " channels for one digitizer; "
                 "the extra entries are ignored.</font>");
          break;
        }
        singleDigiMap.push_back(list[i].toInt());
      }
    }
  }
  file.close();

  LogMsg("Mapping.h | Num. Digi : " + QString::number(mapping.size()));
  for( int i = 0 ; i < (int) mapping.size(); i ++){
    if( i < nDigi ){
      LogMsg("      Digi-" + QString::number(i) + " : " + QString::number(mapping[i].size()) + " Ch. | Digi-"
               +  QString::number(digiManager->GetSerialNumber(i)) + " : "
                + QString::number(digiManager->GetNChannels(i)) + " Ch.");
    }else{
      LogMsg("      Digi-" + QString::number(i) + " : " + QString::number(mapping[i].size()) + " Ch. | No Conneted Digitizer" );
    }
  }

  if( (int) detMaxID.size() != detType.size() ){
    LogMsg("Size of detector Name and detctor max ID does not match.");
    return false;
  }

  /// The check above passes when BOTH are empty -- a Mapping.h with no //C= or //C# line -- and
  /// SOLARISpanel then reads detMaxID[0] on an empty vector.
  if( detMaxID.empty() || detType.isEmpty() ){
    LogMsg("<font style=\"color: red;\">Mapping.h has no detector type (//C=) or max ID (//C#) "
           "line. SOLARIS panel disabled.</font>");
    return false;
  }

  if( nDigiConnected == 0 ) return false;

  //@============= Create SOLAIRS panel
  solarisSetting = new SOLARISpanel(digiManager, nDigi, analysisPath, mapping, detType, detGroupName, detGroupID, detMaxID);
  connect(solarisSetting, &SOLARISpanel::SendLogMsg, this, &MainWindow::LogMsg);
  connect(solarisSetting, &SOLARISpanel::UpdateOtherPanels, this, [=](){ UpdateAllPanel(2);});

  return true;
}

void MainWindow::UpdateAllPanel(int panelID){
  
  printf("%s  %d\n", __func__, panelID);

  switch (panelID) {
    case 0 :{
      if( digiSetting && digiSetting->isVisible()  ) digiSetting->UpdatePanelFromMemory();
      if( solarisSetting && solarisSetting->isVisible() ) solarisSetting->UpdatePanelFromMemory();
    };break;
    case 1 :{
      if( scope && scope->isVisible() ) scope->ReadScopeSettings();
      if( solarisSetting && solarisSetting->isVisible() ) solarisSetting->UpdatePanelFromMemory();
    };break;
    case 2 :{
      if( scope && scope->isVisible() ) scope->ReadScopeSettings();
      if( digiSetting && digiSetting->isVisible() ) digiSetting->UpdatePanelFromMemory();
    }
  }
    
}

//^###################################################################### Open Scaler, when DAQ is running
void MainWindow::OpenScaler(){
  scalar->show();
  if( isACQRunning ) {
    lbScalarACQStatus->setText("<font style=\"color: green;\"><b>ACQ On</b></font>");
  }else{
    lbScalarACQStatus->setText("<font style=\"color: red;\"><b>ACQ Off</b></font>");
  }

  scalarThread->start();

  RepositionScalar();

  if( scalar->isVisible() ) scalar->activateWindow();
}

void MainWindow::RepositionScalar(){
  if( !scalar->isVisible() ) return;
  int x = this->x() - scalar->width() - 50;
  int y = this->y();
  scalar->move(x, y);
}

void MainWindow::resizeEvent(QResizeEvent * event){
  QMainWindow::resizeEvent(event);
  RepositionScalar();
}

void MainWindow::SetUpScalar(){

  scalar->setGeometry(0, 0, 10 + nDigi * 230, (maxNumChannelAcrossDigitizer + 5) * 26 );

  lbLastUpdateTime = new QLabel("Last update : ", scalar);
  lbLastUpdateTime->setAlignment(Qt::AlignCenter);
  scalarLayout->removeWidget(lbLastUpdateTime);
  scalarLayout->addWidget(lbLastUpdateTime, 0, 1, 1, 1 + nDigi);

  lbScalarACQStatus = new QLabel("ACQ status", scalar);
  lbScalarACQStatus->setAlignment(Qt::AlignCenter);
  scalarLayout->removeWidget(lbScalarACQStatus);
  scalarLayout->addWidget(lbScalarACQStatus, 1, 1, 1, 1 + nDigi);

  // QPushButton * bnUpdateScaler = new QPushButton("Manual Update", scalar);
  // scalarLayout->addWidget(bnUpdateScaler, 2, 1, 1, 1 + nDigi);
  // connect(bnUpdateScaler, &QPushButton::clicked, this, &MainWindow::UpdateScalar);

  ///==== create the 1st row
  int rowID = 5;

  for( int ch = 0; ch < maxNumChannelAcrossDigitizer; ch++){

    if( ch == 0 ){
      QLabel * lbCH_H = new QLabel("Ch", scalar); 
      scalarLayout->addWidget(lbCH_H, rowID, 0);
    }  

    rowID ++;
    QLabel * lbCH = new QLabel(QString::number(ch), scalar);
    lbCH->setAlignment(Qt::AlignCenter);
    scalarLayout->addWidget(lbCH, rowID, 0);
  }
  
  ///===== create the trigger and accept
  leTrigger = new QLineEdit**[nDigi];
  leAccept = new QLineEdit**[nDigi];
  lbFileSize = new QLabel *[nDigi];
  for( int iDigi = 0; iDigi < nDigi; iDigi++){
    rowID = 3;
    lbFileSize[iDigi] = new QLabel("file Size", scalar);
    lbFileSize[iDigi]->setAlignment(Qt::AlignCenter);
    leTrigger[iDigi] = new QLineEdit *[digiManager->GetNChannels(iDigi)];
    leAccept[iDigi] = new QLineEdit *[digiManager->GetNChannels(iDigi)];
    for( int ch = 0; ch < digiManager->GetNChannels(iDigi); ch++){

      if( ch == 0 ){
          QLabel * lbDigi = new QLabel("Digi-" + QString::number(digiManager->GetSerialNumber(iDigi)), scalar); 
          lbDigi->setAlignment(Qt::AlignCenter);
          scalarLayout->addWidget(lbDigi, rowID, 2*iDigi+1, 1, 2);
          rowID ++;

          scalarLayout->addWidget(lbFileSize[iDigi], rowID, 2*iDigi+1, 1, 2);
          rowID ++;

          QLabel * lbA = new QLabel("Triggers [Hz]", scalar);
          lbA->setAlignment(Qt::AlignCenter);
          scalarLayout->addWidget(lbA, rowID, 2*iDigi+1);
          QLabel * lbB = new QLabel("Accepted [Hz]", scalar);
          lbB->setAlignment(Qt::AlignCenter);
          scalarLayout->addWidget(lbB, rowID, 2*iDigi+2);
      }
    
      rowID ++;
      
      leTrigger[iDigi][ch] = new QLineEdit(scalar);
      leTrigger[iDigi][ch]->setReadOnly(true);
      leTrigger[iDigi][ch]->setAlignment(Qt::AlignRight);
      scalarLayout->addWidget(leTrigger[iDigi][ch], rowID, 2*iDigi+1);

      leAccept[iDigi][ch] = new QLineEdit(scalar);
      leAccept[iDigi][ch]->setReadOnly(true);
      leAccept[iDigi][ch]->setAlignment(Qt::AlignRight);
      leAccept[iDigi][ch]->setStyleSheet("background-color: #F0F0F0;");
      scalarLayout->addWidget(leAccept[iDigi][ch], rowID, 2*iDigi+2);
    }
  }

}


void MainWindow::CleanUpScalar(){

  if( leTrigger == nullptr ) return;

  for( int i = 0; i < nDigi; i++){
    for( int ch = 0; ch < digiManager->GetNChannels(i); ch ++){
      delete leTrigger[i][ch];
      delete leAccept[i][ch];
    }
    delete lbFileSize[i];
    delete [] leTrigger[i];
    delete [] leAccept[i];
  }
  delete [] lbFileSize;
  delete [] leTrigger;
  delete [] leAccept;
  lbFileSize = nullptr;
  leTrigger = nullptr;
  leAccept = nullptr;

  //Clean up QLabel
  QList<QLabel *> labelChildren = scalar->findChildren<QLabel *>();
  for( int i = 0; i < labelChildren.size(); i++) delete labelChildren[i];

}

void MainWindow::UpdateScalar(){
  if( !digiManager ) return;
  if( scalar == nullptr ) return;
  if( scalar->isVisible() == false ) return;

  lbLastUpdateTime->setText("Last update: " + QDateTime::currentDateTime().toString("MM.dd hh:mm:ss"));

  if( influx && scalarOutputInflux) influx->ClearDataPointsBuffer();
  /// The unguarded std::stoul that master fixes here is gone from this layer: the scalar read now
  /// happens in DigiManager::GetScalarSnapshot(), where ParseCounter() does the non-throwing parse.
  double localAcceptRate[MaxNumberOfChannel] = {0};

  unsigned long totalFileSize = 0;
  for( int iDigi = 0; iDigi < nDigi; iDigi++ ){
    if( digiManager->IsDummy(iDigi) ) continue;

    auto snap = digiManager->GetScalarSnapshot(iDigi);

    /// Host clock, once per board per tick, read AFTER the snapshot so the interval spans exactly
    /// the work that produced these counts.
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t acceptedBaseNs = oldAcceptedTimeNs[iDigi];
    int nCh = std::min((int) digiManager->GetNChannels(iDigi), (int) MaxNumberOfChannel);

    for( int ch = 0; ch < nCh; ch++ ){
      unsigned long time = snap.realTime[ch];
      unsigned long kaka = snap.savedCount[ch];

      if( digiManager->GetModelName(iDigi) == "VX2730" ){ time = time / 4; }

      leTrigger[iDigi][ch]->setText(QString::number(snap.trgRate[ch]));

      /// Accepted rate. BOTH modes now mean the same thing -- hits ReadData() delivered, per second
      /// of host time -- but they are measured in different processes and cannot share a number:
      ///   broker mode    -> BrokerServer::PublishScalar counts ITS OWN ring (authoritative).
      ///                     The GUI's digi[] here is a SetDummy placeholder whose ring never fills,
      ///                     and the client ring is capped by HIT-CAP (1000 hits/ch/publish), so a
      ///                     GUI-side count would read 0, or under-count above ~10 kHz/ch. Both
      ///                     plausible-looking wrong answers. AGENT.md §30.
      ///   standalone     -> count the local ring here.
      /// The FORMULA is shared (macro.h AcceptRateFromDelta) so the two cannot drift; only the
      /// counter's location differs. master:235be4e had one process and needed no such split.
      if( useBrokerMode ){
        localAcceptRate[ch] = snap.acceptRate[ch];
      } else {
        const uint64_t acc = digiManager->GetRingBuffer(iDigi, ch).index();
        localAcceptRate[ch] = AcceptRateFromDelta(acc, oldAcceptedCount[iDigi][ch], nowNs, acceptedBaseNs);
        oldAcceptedCount[iDigi][ch] = acc;
      }

      /// outside the if: broker mode does not need these to work out the accept rate, but the elog
      /// template reads them for <Bd:Ch:SavedCount> and <Bd:Ch:Realtime>, which would otherwise be
      /// stuck at zero whenever the GUI runs against the broker.
      oldSavedCount[iDigi][ch] = kaka;
      oldTimeStamp[iDigi][ch] = time;

      /// keep the rates, the elog template reads them at stop-run without touching the hardware
      lastTrgRate[iDigi][ch] = snap.trgRate[ch];
      lastAcceptRate[iDigi][ch] = localAcceptRate[ch];

      leAccept[iDigi][ch]->setText(QString::number(localAcceptRate[ch],'f', 1));
    }

    oldAcceptedTimeNs[iDigi] = nowNs;   /// baseline for next tick, AFTER every channel read it

    lbFileSize[iDigi]->setText(QString::number(snap.totalFileSize/1024./1024.) + " MB");

    if( influx && scalarOutputInflux ){
      for( int ch = 0; ch < nCh; ch++ ){
        influx->AddDataPoint("Rate,Bd=" + std::to_string(digiManager->GetSerialNumber(iDigi)) + ",Ch=" + QString::number(ch).rightJustified(2, '0').toStdString() + " value=" + std::to_string(snap.trgRate[ch]));
        if( !std::isnan(localAcceptRate[ch]) ) influx->AddDataPoint("AccpRate,Bd=" + std::to_string(digiManager->GetSerialNumber(iDigi)) + ",Ch=" + QString::number(ch).rightJustified(2, '0').toStdString() + " value=" + std::to_string(localAcceptRate[ch]));
      }
    }
    totalFileSize += snap.totalFileSize;
  }

  if( influx && influx->GetDataLength() > 0 && scalarOutputInflux ){
    if( chkSaveRun->isChecked() ) influx->AddDataPoint("FileSize value=" + std::to_string(totalFileSize));
    influx->WriteData(DatabaseName.toStdString());
    influx->ClearDataPointsBuffer();
  }

  if( digiSetting && digiSetting->isVisible() ) digiSetting->UpdateStatus();
  if( solarisSetting && solarisSetting->isVisible() ) solarisSetting->UpdateThreshold();

}

//*######################################################################
//*###################################################################### Program Settings
void MainWindow::ProgramSettingsPanel(){

  LogMsg("Open <b>Program Settings</b>.");

  QDialog dialog(this);
  dialog.setWindowTitle("Program Settings");
  dialog.setGeometry(0, 0, 700, 800);
  dialog.setWindowFlags(Qt::Dialog | Qt::WindowTitleHint);

  QGridLayout * layout = new QGridLayout(&dialog);
  layout->setVerticalSpacing(5);

  unsigned int rowID = 0;

  //-------- Instruction
  QPlainTextEdit * helpInfo = new QPlainTextEdit(&dialog);
  helpInfo->setReadOnly(true);
  helpInfo->setStyleSheet("background-color: #F3F3F3;");
  helpInfo->setLineWrapMode(QPlainTextEdit::LineWrapMode::WidgetWidth);
  
  
  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Analysis Path  </font> is the path of \
                           the folder of the analysis code. Can be omitted.");

  helpInfo->appendHtml("<p></p>");
 
  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Analysis Path  </font> is the path of \
                           the folder of the analysis code. Can be omitted.");

  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Data Path  </font> is the path of the \
                             <b>parents folder</b> of data will store. ");  
  helpInfo->appendHtml("<font style=\"color : blue;\">  Exp Name  </font> is the name of the experiment. \
                         This set the exp. folder under the <font style=\"color : blue;\">  Data Path  </font>.\
                        The experiment data will be saved under this folder. e.g. <font style=\"color : blue;\">Data Path/Exp Name</font>.");
  helpInfo->appendHtml("For User links to Analysis folder and use the New/Change/Reload/Exp button, the Exp Name will be overwriten.");

  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Save runs in sub-folders </font> means \
                            saving each run in indivuial subfolder. e.g. <font style=\"color : blue;\">Data Path/Exp Name/runXXX</font>.");


  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Digitizers IP List </font> is the list of IP \
                           digi of the digitizers IP. Break by \",\", continue by \"-\". e.g. 192.168.0.100,102  for 2 digitizers, or 192.168.0.100-102 for 3 digitizers.");
  
  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Analysis Path  </font> is the path of \
                           the folder of the analysis code. Can be omitted.");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Database IP </font> or <font style=\"color : blue;\">  Elog IP </font> can be empty. In that case, no database and elog will be used.");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Elog Port </font> can be empty, it defaults to <b>" + defaultElogPort + "</b>.");
  helpInfo->appendHtml("<font style=\"color : blue;\">  Elog Name </font> is the elog logbook. \
Leave <b>same as Exp Name</b> ticked unless the logbook is named differently from the experiment.");

  helpInfo->appendHtml("<p></p>");
  helpInfo->appendHtml(" * items can be ommitted");

  layout->addWidget(helpInfo, rowID, 0, 1, 4);

  //-------- Program Setting Path
  // rowID ++;
  // QLabel *lbSaveSettingPath = new QLabel("Settings Save Path", &dialog);
  // lbSaveSettingPath->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  // layout->addWidget(lbSaveSettingPath, rowID, 0);
  // lSaveSettingPath = new QLineEdit(programSettingsPath, &dialog); layout->addWidget(lSaveSettingPath, rowID, 1, 1, 2);

  // QPushButton * bnSaveSettingPath = new QPushButton("browser", &dialog); layout->addWidget(bnSaveSettingPath, rowID, 3);
  // connect(bnSaveSettingPath, &QPushButton::clicked, this, [=](){this->OpenDirectory(0);});

  //-------- data Path
  rowID ++;
  QLabel *lbDataPath = new QLabel("Data Path", &dialog); 
  lbDataPath->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbDataPath, rowID, 0);
  lExpDataPath = new QLineEdit(masterExpDataPath, &dialog); layout->addWidget(lExpDataPath, rowID, 1, 1, 2);

  QPushButton * bnDataPath = new QPushButton("browser", &dialog); layout->addWidget(bnDataPath, rowID, 3);
  connect(bnDataPath, &QPushButton::clicked, this, [=](){this->OpenDirectory(2);});

  //-------- Is Save single folder
  rowID ++;
  chkSaveSubFolder = new QCheckBox("Save runs in sub-folders", this); 
  chkSaveSubFolder->setChecked(isSaveSubFolder);
  layout->addWidget(chkSaveSubFolder, rowID, 1);

  //-------- Exp Name Temp
  rowID ++;
  QLabel *lbExpNameTemp = new QLabel("Exp Name", &dialog); 
  lbExpNameTemp->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbExpNameTemp, rowID, 0);
  lExpName = new QLineEdit(expName, &dialog); layout->addWidget(lExpName, rowID, 1, 1, 2);

  //-------- Digitizer IP
  rowID ++;
  QLabel *lbIPDomain = new QLabel("Digitizers IP List", &dialog); 
  lbIPDomain->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbIPDomain, rowID, 0);
  lIPDomain = new QLineEdit(IPListStr, &dialog); layout->addWidget(lIPDomain, rowID, 1, 1, 2);

  //-------- Broker mode
  rowID ++;
  chkBrokerMode = new QCheckBox("Use Broker Mode", &dialog);
  chkBrokerMode->setChecked(useBrokerMode);
  layout->addWidget(chkBrokerMode, rowID, 1, 1, 2);

  rowID ++;
  QLabel *lbBrokerIP = new QLabel("Broker IP", &dialog);
  lbBrokerIP->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbBrokerIP, rowID, 0);
  lBrokerIP = new QLineEdit(brokerIP, &dialog); layout->addWidget(lBrokerIP, rowID, 1);
  QLabel *lbBrokerCmdPort = new QLabel("Cmd Port", &dialog);
  lbBrokerCmdPort->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbBrokerCmdPort, rowID, 2);
  lBrokerCmdPort = new QLineEdit(QString::number(brokerCmdPort), &dialog); layout->addWidget(lBrokerCmdPort, rowID, 3);

  rowID ++;
  QLabel *lbBrokerPubPort = new QLabel("Pub Port", &dialog);
  lbBrokerPubPort->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbBrokerPubPort, rowID, 2);
  lBrokerPubPort = new QLineEdit(QString::number(brokerPubPort), &dialog); layout->addWidget(lBrokerPubPort, rowID, 3);

  // Enable/disable broker fields based on checkbox
  auto updateBrokerFields = [=](){
    bool on = chkBrokerMode->isChecked();
    lBrokerIP->setEnabled(on);
    lBrokerCmdPort->setEnabled(on);
    lBrokerPubPort->setEnabled(on);
  };
  updateBrokerFields();
  connect(chkBrokerMode, &QCheckBox::toggled, this, [=](){ updateBrokerFields(); });

  //------- add a separator
  rowID ++;
  QFrame * line = new QFrame;
  line->setFrameShape(QFrame::HLine);
  line->setFrameShadow(QFrame::Sunken);

  layout->addWidget(line, rowID, 0, 1, 4);

  //-------- analysis Path
  rowID ++;
  QLabel *lbAnalysisPath = new QLabel("Analysis Path *", &dialog);
  lbAnalysisPath->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbAnalysisPath, rowID, 0);
  lAnalysisPath = new QLineEdit(analysisPath, &dialog); layout->addWidget(lAnalysisPath, rowID, 1, 1, 2);

  QPushButton * bnAnalysisPath = new QPushButton("browser", &dialog); layout->addWidget(bnAnalysisPath, rowID, 3);
  connect(bnAnalysisPath, &QPushButton::clicked, this, [=](){this->OpenDirectory(1);});

  //-------- DataBase IP
  rowID ++;
  QLabel *lbDatbaseIP = new QLabel("Database IP *", &dialog); 
  lbDatbaseIP->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbDatbaseIP, rowID, 0);
  lDatbaseIP = new QLineEdit(DatabaseIP, &dialog); layout->addWidget(lDatbaseIP, rowID, 1, 1, 2);
  //-------- DataBase name
  rowID ++;
  QLabel *lbDatbaseName = new QLabel("Database Name *", &dialog);
  lbDatbaseName->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbDatbaseName, rowID, 0);
  lDatbaseName = new QLineEdit(DatabaseName, &dialog); layout->addWidget(lDatbaseName, rowID, 1, 1, 2);
  //-------- DataBase Token
  rowID ++;
  QLabel *lbDatbaseToken = new QLabel("Database Token *", &dialog);
  lbDatbaseToken->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbDatbaseToken, rowID, 0);
  lDatbaseToken = new QLineEdit(DatabaseToken, &dialog); layout->addWidget(lDatbaseToken, rowID, 1, 1, 2);

  //-------- Elog Name
  rowID ++;
  QLabel *lbElogName = new QLabel("Elog Name *", &dialog);
  lbElogName->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbElogName, rowID, 0);
  /// seed from GetElogName(), not ElogName, so a ticked box shows the Exp Name instead of an empty box
  lElogName = new QLineEdit(GetElogName(), &dialog); layout->addWidget(lElogName, rowID, 1);
  lElogName->setEnabled(!ElogNameSameAsExp);

  chkElogSameAsExp = new QCheckBox("same as Exp Name", &dialog);
  chkElogSameAsExp->setChecked(ElogNameSameAsExp);
  layout->addWidget(chkElogSameAsExp, rowID, 2);

  connect(chkElogSameAsExp, &QCheckBox::toggled, this, [=](bool same){
    lElogName->setEnabled(!same);
    if( same ) lElogName->setText(lExpName->text());
  });
  /// keep the mirror live while the box is ticked and the user retypes the Exp Name in the same dialog
  connect(lExpName, &QLineEdit::textChanged, this, [=](const QString & text){
    if( chkElogSameAsExp->isChecked() ) lElogName->setText(text);
  });

  //-------- Elog IP
  rowID ++;
  QLabel *lbElogIP = new QLabel("Elog IP *", &dialog);
  lbElogIP->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbElogIP, rowID, 0);
  lElogIP = new QLineEdit(ElogIP, &dialog); layout->addWidget(lElogIP, rowID, 1, 1, 2);

  //-------- Elog Port
  rowID ++;
  QLabel *lbElogPort = new QLabel("Elog Port *", &dialog);
  lbElogPort->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbElogPort, rowID, 0);
  lElogPort = new QLineEdit(ElogPort, &dialog); layout->addWidget(lElogPort, rowID, 1, 1, 2);
  lElogPort->setValidator(new QIntValidator(1, 65535, lElogPort));
  lElogPort->setPlaceholderText(defaultElogPort);

  //-------- Elog SSL
  rowID ++;
  chkElogSSL = new QCheckBox("Use SSL (https) for elog", &dialog);
  chkElogSSL->setChecked(ElogUseSSL);
  layout->addWidget(chkElogSSL, rowID, 1);

  //-------- Elog User
  rowID ++;
  QLabel *lbElogUser = new QLabel("Elog User *", &dialog);
  lbElogUser->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbElogUser, rowID, 0);
  lElogUser = new QLineEdit(ElogUser, &dialog); layout->addWidget(lElogUser, rowID, 1, 1, 2);

  //-------- Elog User
  rowID ++;
  QLabel *lbElogPWD = new QLabel("Elog Password *", &dialog);
  lbElogPWD->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lbElogPWD, rowID, 0);
  lElogPWD = new QLineEdit(ElogPWD, &dialog); layout->addWidget(lElogPWD, rowID, 1, 1, 2);

  rowID ++;
  QPushButton *button1 = new QPushButton("OK and Save", &dialog);
  layout->addWidget(button1, rowID, 1);
  QObject::connect(button1, &QPushButton::clicked, this, [=](){
    
    IPListStr = lIPDomain->text();
    DatabaseIP = lDatbaseIP->text();
    DatabaseName = lDatbaseName->text();
    DatabaseToken = lDatbaseToken->text();
    analysisPath = lAnalysisPath->text();
    masterExpDataPath = lExpDataPath->text();
    {
      QString why;
      if( CheckExpName(lExpName->text(), why) ){
        expName = lExpName->text();
      }else{
        LogMsg("<font style=\"color : red;\">Exp Name <b>" + lExpName->text().toHtmlEscaped() + "</b> not accepted: " + why
               + " Kept <b>" + expName.toHtmlEscaped() + "</b>.</font>");
      }
    }
    ElogIP = lElogIP->text();
    ElogPort = lElogPort->text().isEmpty() ? defaultElogPort : lElogPort->text();
    ElogUseSSL = chkElogSSL->isChecked();
    ElogUser = lElogUser->text();
    ElogPWD = lElogPWD->text();
    ElogNameSameAsExp = chkElogSameAsExp->isChecked();
    ElogName = lElogName->text();
    /// an unticked-but-empty Elog Name is a broken state; fall back to the default rather than
    /// silently writing to no logbook at all
    if( !ElogNameSameAsExp && ElogName.isEmpty() ){
      ElogNameSameAsExp = true;
      LogMsg("Elog Name is empty, reverted to <b>same as Exp Name</b>.");
    }
    useBrokerMode = chkBrokerMode->isChecked();
    brokerIP = lBrokerIP->text();
    brokerCmdPort = lBrokerCmdPort->text().toInt();
    brokerPubPort = lBrokerPubPort->text().toInt();

    SaveProgramSettings();

    bnProgramSettings->setStyleSheet("");
    bnNewExp->setEnabled(true);

    if( !IPListStr.isEmpty() ){
      DecodeIPList();
      bnOpenDigitizers->setEnabled(true);
    }else{
      bnProgramSettings->setStyleSheet("color: red;");
      LogMsg("<font style=\"color : red;\">Digitizer IP list is empty.</font>");
    }

    SetupInflux();
    SetupElog();

    expDataPath = masterExpDataPath + "/" + expName;
    OpenLogFile();   /// P36: the log file follows the experiment
    rawDataPath = expDataPath + "/data_raw/";
    rootDataPath = expDataPath + "/root_data/";    
    QString pcName = qEnvironmentVariable("PCName");
    if( pcName == "solaris-daq" ){
      LogMsg("This is SOLARIS DAQ....");
      rawDataPath = expDataPath + "/";
      LogMsg("Raw Data Path : " + rawDataPath);
      rootDataPath = "/mnt/data1/" + expName + "/";
      LogMsg("Root Data Path : " + rootDataPath);
    }
    leExpName->setText(expName);
    leRawDataPath->setText(rawDataPath);
    
    CreateRawDataFolder();

    LoadExpNameSh();

    if(analysisPath.isEmpty()) bnNewExp->setEnabled(false);

  });
  QObject::connect(button1, &QPushButton::clicked, &dialog, &QDialog::accept);
  
  QPushButton *button2 = new QPushButton("Cancel", &dialog);
  layout->addWidget(button2, rowID, 2);
  QObject::connect(button2, &QPushButton::clicked, this, [=](){this->LogMsg("Cancel <b>Program Settings</b>");});
  QObject::connect(button2, &QPushButton::clicked, &dialog, &QDialog::reject);

  layout->setColumnStretch(0, 2);
  layout->setColumnStretch(1, 2);
  layout->setColumnStretch(2, 2);
  layout->setColumnStretch(3, 1);

  button1->setFocus();

  dialog.exec();
}

bool MainWindow::LoadProgramSettings(){

  QString settingFile = QDir::current().absolutePath() + "/programSettings.txt";

  LogMsg("Loading <b>" + settingFile + "</b> for Program Settings.");

  QFile file(settingFile);

  bool ret = false;

  //initialized
  masterExpDataPath = "";
  isSaveSubFolder = false;
  expName = "";
  IPListStr = "";
  analysisPath = "";
  DatabaseIP = "";
  DatabaseName = "";
  DatabaseToken = "";
  ElogIP = "";
  ElogPort = defaultElogPort;
  ElogUseSSL = true; // matches the default port 443
  ElogUser = "";
  ElogPWD = "";
  ElogName = "";
  ElogNameSameAsExp = true; // matches the old behaviour: the logbook is the expName
  useBrokerMode = false;
  brokerIP = "localhost";
  brokerCmdPort = 5555;
  brokerPubPort = 5556;

  if( !file.open(QIODevice::Text | QIODevice::ReadOnly) ) {
    LogMsg("<b>" + settingFile + "</b> not found.");
    LogMsg("Please Open the <font style=\"color : red;\">Program Settings </font>");
  }else{
  
    QTextStream in(&file);
    QString line = in.readLine();

    int count = 0;
    while( !line.isNull()){
      if( line.left(6) == "//----") break;

      switch (count){
        case  0 : masterExpDataPath     = line; break;
        case  1 : isSaveSubFolder = (line == "SubFolder" ?  true : false); break;
        case  2 : expName         = line; break;
        case  3 : IPListStr       = line; break;
        case  4 : analysisPath    = line; break;
        case  5 : DatabaseIP      = line; break;
        case  6 : DatabaseName    = line; break;
        case  7 : DatabaseToken   = line; break;
        case  8 : ElogIP          = line; break;
        case  9 : ElogUser        = line; break;
        case 10 : ElogPWD         = line; break;
        case 11 : ElogPort        = line; break; // appended after ElogPWD to stay compatible with older setting files
        case 12 : ElogUseSSL      = (line == "SSL" ? true : false); break;
        case 13 : ElogName        = line; break; // appended after ElogUseSSL, older setting files simply stop at 12
        case 14 : ElogNameSameAsExp = (line == "SameAsExp" ? true : false); break;
        /// the broker fields sit after the elog block, so a programSettings.txt written by the
        /// standalone build still reads correctly here and simply stops at 14.
        // index MUST match ProgramSettingsBrokerModeIndex in core/macro.h -- see the
        // drift note there. GUI/main.cpp reads the same field to decide the DAQ lock.
        case ProgramSettingsBrokerModeIndex : useBrokerMode  = (line == "1"); break;
        case 16 : brokerIP       = line; break;
        case 17 : brokerCmdPort  = line.toInt(); break;
        case 18 : brokerPubPort  = line.toInt(); break;
      }

      count ++;
      line = in.readLine();
      // printf("%d | %s \n", count, line.toStdString().c_str());
    }

    if( ElogPort.isEmpty() ) ElogPort = defaultElogPort;
    if( count <= 12 ) ElogUseSSL = (ElogPort == "443"); // setting file older than the SSL option, derive it from the port

    if( count >= 3 ) {

      // Auto-detect broker: try to ping it with a raw ZMQ socket (1 second timeout)
      {
        std::string cmdEP = "tcp://" + brokerIP.toStdString() + ":" + std::to_string(brokerCmdPort);
        LogMsg("Probing broker at " + QString::fromStdString(cmdEP) + " ...");

        void* ctx = zmq_ctx_new();
        void* sock = zmq_socket(ctx, ZMQ_REQ);
        int timeout = 1000;
        zmq_setsockopt(sock, ZMQ_SNDTIMEO, &timeout, sizeof(timeout));
        zmq_setsockopt(sock, ZMQ_RCVTIMEO, &timeout, sizeof(timeout));
        int linger = 0;
        zmq_setsockopt(sock, ZMQ_LINGER, &linger, sizeof(linger));

        useBrokerMode = false;
        if (zmq_connect(sock, cmdEP.c_str()) == 0) {
          // Send ping (REQ_PING = 0xF0)
          uint8_t pingMsg[] = {0xF0, 0x00};
          if (zmq_send(sock, pingMsg, 2, 0) == 2) {
            uint8_t buf[16];
            int n = zmq_recv(sock, buf, sizeof(buf), 0);
            if (n >= 2 && buf[0] == 0xF0) { // RSP_PONG
              useBrokerMode = true;
            }
          }
        }
        zmq_close(sock);
        zmq_ctx_destroy(ctx);

        LogMsg("Broker " + QString(useBrokerMode ? "<b>detected</b>" : "not found") + ".");
      }
      if (useBrokerMode) {
        LogMsg("<font style=\"color:blue;\"><b>Broker detected</b> at " + brokerIP + ":" + QString::number(brokerCmdPort) + "</font>");
        setWindowTitle("FSU SOLARIS DAQ [Broker : " + brokerIP + "]");
      } else {
        setWindowTitle("FSU SOLARIS DAQ [Standalone]");
      }

      logMsgHTMLMode = false;
      LogMsg("          Analysis Path : " + analysisPath);
      LogMsg("            Database IP : " + DatabaseIP);
      LogMsg("          Database Name : " + DatabaseName);
      LogMsg("         Database Token : " + maskText(DatabaseToken));
      LogMsg("                 ElogIP : " + ElogIP);
      LogMsg("              Elog Port : " + ElogPort);
      LogMsg("               Elog SSL : " + QString(ElogUseSSL ? "Yes" : "No"));
      LogMsg("              Elog User : " + ElogUser);
      LogMsg("          Elog Password : " + maskText(ElogPWD));
      LogMsg("          Exp Data Path : " + masterExpDataPath);
      LogMsg("Save Runs in SubFolders : " +  QString(isSaveSubFolder ? "Yes" : "No") );
      LogMsg("              Exp. Name : " + expName);
      LogMsg("              Elog Name : " + GetElogName() + (ElogNameSameAsExp ? "  (same as Exp Name)" : ""));
      LogMsg("          Digi. IP List : " + IPListStr);
      LogMsg("          Broker Mode   : " + QString(useBrokerMode ? "Yes (broker detected)" : "No (standalone)"));
      logMsgHTMLMode = true;

      expDataPath = masterExpDataPath + "/" + expName;
      OpenLogFile();   /// P36: the log file follows the experiment
      rawDataPath = expDataPath + "/data_raw/";
      rootDataPath = expDataPath + "/root_data/";

      QString pcName = qEnvironmentVariable("PCName");
      if( pcName == "solaris-daq" ){
        LogMsg("This is SOLARIS DAQ....");
        rawDataPath = expDataPath + "/";
        LogMsg("Raw Data Path : " + rawDataPath);
        rootDataPath = "/mnt/data1/" + expName + "/";
        LogMsg("Root Data Path : " + rootDataPath);
      }

      leExpName->setText(expName);
      
      ret = true;
    }else{
      LogMsg("Settings are not complete.");
      LogMsg("Please Open the <font style=\"color : red;\">Program Settings </font>");
    }
  }

  if( ret ){

    //CHeck data path exist
    QDir dir(rawDataPath);

    if (!dir.exists()) {
      LogMsg("<font style=\"color : red;\">Raw data path " +  rawDataPath + " does not exist.</font>");
      bnProgramSettings->setStyleSheet("color: red;");
      bnOpenDigitizers->setEnabled(false);
      bnNewExp->setEnabled(false);
      // return false;
    }else{
      QFileInfo dirInfo(dir.absolutePath());
      if( !dirInfo.isWritable() ){
        LogMsg("<font style=\"color : red;\">Raw data path " +  rawDataPath + " is not writable.</font>");
        bnProgramSettings->setStyleSheet("color: red;");
        bnOpenDigitizers->setEnabled(false);
        bnNewExp->setEnabled(false);
        // return false;
      }else{
        leRawDataPath->setText(rawDataPath);
        leExpName->setText(expName);
      }
    }

    if( !IPListStr.isEmpty() && dir.exists() ){
      bnOpenDigitizers->setEnabled(true);
      bnOpenDigitizers->setStyleSheet("color:red;");
      DecodeIPList();
      SetupInflux();
      SetupElog();
    }else if( useBrokerMode ){
      // Broker mode: IP list not required, broker manages digitizers
      bnOpenDigitizers->setEnabled(true);
      SetupInflux();
      SetupElog();
    }else{
      LogMsg("<font style=\"color : red;\">Digitizer IP list is empty.</font>");
      bnProgramSettings->setStyleSheet("color: red;");
      bnOpenDigitizers->setEnabled(false);
      return false;
    }

    if(analysisPath.isEmpty()) {
      LogMsg("Analysis Path is empty.");
      bnNewExp->setEnabled(false);
      // return false;
    }

    return true;

  }else{

    bnProgramSettings->setStyleSheet("color: red;");
    bnNewExp->setEnabled(false);
    bnOpenDigitizers->setEnabled(false);
    return false;
  }
}

void MainWindow::SaveProgramSettings(){

  if( masterExpDataPath.isEmpty() ){
    LogMsg("<font style=\"color : red;\">Exp Data Path is empty.</font>");
    return;
  }

  QFile file(programPath + "/programSettings.txt");
  
  file.open(QIODevice::Text | QIODevice::WriteOnly);

  // file.write((programSettingsPath+"\n").toStdString().c_str());
  file.write((masterExpDataPath+"\n").toStdString().c_str());
  file.write( chkSaveSubFolder->isChecked()  ? "SubFolder\n" : "SingleFolder\n" );
  file.write((expName+"\n").toStdString().c_str());
  file.write((IPListStr+"\n").toStdString().c_str());
  file.write((analysisPath+"\n").toStdString().c_str());
  file.write((DatabaseIP+"\n").toStdString().c_str());
  file.write((DatabaseName+"\n").toStdString().c_str());
  file.write((DatabaseToken+"\n").toStdString().c_str());
  file.write((ElogIP+"\n").toStdString().c_str());
  file.write((ElogUser+"\n").toStdString().c_str());
  file.write((ElogPWD+"\n").toStdString().c_str());
  file.write((ElogPort+"\n").toStdString().c_str());
  file.write( ElogUseSSL ? "SSL\n" : "NoSSL\n" );
  file.write((ElogName+"\n").toStdString().c_str());
  file.write( ElogNameSameAsExp ? "SameAsExp\n" : "OwnElogName\n" );
  file.write((QString(useBrokerMode ? "1" : "0")+"\n").toStdString().c_str());
  file.write((brokerIP+"\n").toStdString().c_str());
  file.write((QString::number(brokerCmdPort)+"\n").toStdString().c_str());
  file.write((QString::number(brokerPubPort)+"\n").toStdString().c_str());
  file.write("//------------end of file.");
  
  file.close();
  LogMsg("Saved program settings to <b>"+programPath + "/programSettings.txt</b>.");

}

void MainWindow::OpenDirectory(int id){ 
  QFileDialog fileDialog(this);
  fileDialog.setFileMode(QFileDialog::Directory);
  fileDialog.exec();

  //qDebug() << fileDialog.selectedFiles();
  
  switch (id){
    // case 0 : lSaveSettingPath->setText(fileDialog.selectedFiles().at(0)); break;
    case 1 : lAnalysisPath->setText(fileDialog.selectedFiles().at(0)); break;
    case 2 : lExpDataPath->setText(fileDialog.selectedFiles().at(0)); break;
    // case 3 : lRootDataPath->setText(fileDialog.selectedFiles().at(0)); break;
  }
}

void MainWindow::DecodeIPList(){
  //------- decode IPListStr
  nDigi = 0;
  IPList.clear();
  QStringList parts = IPListStr.replace(' ', "").split(".");
  QString IPDomain = parts[0] + "." + parts[1] + "." + parts[2] + ".";
  parts = parts[3].split(",");
  for(int i = 0; i < parts.size(); i++){
    if( parts[i].indexOf("-") != -1){
        QStringList haha = parts[i].split("-");
        for( int j = haha[0].toInt();  j <= haha.last().toInt(); j++){
          IPList << IPDomain + QString::number(j);
        }
    }else{
      IPList << IPDomain + parts[i];
    }
  }
  nDigi = IPList.size();
  if( nDigi > MaxNumberOfDigitizer ){
    LogMsg("<font style=\"color:red;\">Number of digitizers (" + QString::number(nDigi) + ") exceeds MaxNumberOfDigitizer (" + QString::number(MaxNumberOfDigitizer) + "). Clamping.</font>");
    nDigi = MaxNumberOfDigitizer;
  }
}

//*######################################################################
//*###################################################################### Setup new exp

void MainWindow::SetupNewExpPanel(){

  LogMsg("Open <b>New/Change/Reload Exp</b>.");

  QDialog dialog(this);
  dialog.setWindowTitle("Setup / change Experiment");
  dialog.setGeometry(0, 0, 500, 500);
  dialog.setWindowFlags(Qt::Dialog | Qt::WindowTitleHint | Qt::CustomizeWindowHint);

  QGridLayout * layout = new QGridLayout(&dialog);
  layout->setVerticalSpacing(5);

  unsigned short rowID = 0;

  //------- instruction
  QPlainTextEdit * instr = new QPlainTextEdit(&dialog);
  layout->addWidget(instr, rowID, 0, 1, 4);
  instr->setReadOnly(true);
  instr->setStyleSheet("background-color: #F3F3F3;");
  instr->appendHtml("Setup new experiment will do following things:");
  instr->appendHtml("<b>0,</b> Check the git repository in <font style=\"color:blue;\">Analysis Path</font>");
  instr->appendHtml("<b>1,</b> Add a new local branch in <font style=\"color:blue;\">Analysis Path</font>. User need to manually push to remote.");
  instr->appendHtml("<b>2,</b> Create folder in <font style=\"color:blue;\">Data Path</font> and <font style=\"color:blue;\">Root Data Path</font>");
  instr->appendHtml("<b>3,</b> Create Symbolic links in <font style=\"color:blue;\">Analysis Path</font>");
  instr->appendHtml("<p></p>");
  instr->appendHtml("If <font style=\"color:blue;\">Use Git</font> is <b>checked</b>, \
                    the repository <b>MUST</b> be clean. \
                    It will then create a new branch with the <font style=\"color:blue;\">New Exp Name </font> \
                    or change to pre-exist branch.");

  //------- Analysis Path
  rowID ++;
  QLabel * l1 = new QLabel("Analysis Path ", &dialog);
  l1->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(l1, rowID, 0);

  QLineEdit * le1 = new QLineEdit(analysisPath, &dialog);
  le1->setReadOnly(true);
  layout->addWidget(le1, rowID, 1, 1, 3);

  // //------- Exp Data Path
  rowID ++;
  QLabel * l2 = new QLabel("Data Path ", &dialog);
  l2->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(l2, rowID, 0);

  QLineEdit * le2 = new QLineEdit(masterExpDataPath, &dialog);
  le2->setReadOnly(true);
  layout->addWidget(le2, rowID, 1, 1, 3);

  // //------- Root Data Path
  // rowID ++;
  // QLabel * l2a = new QLabel("Root Data Path ", &dialog);
  // l2a->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  // layout->addWidget(l2a, rowID, 0);

  // QLineEdit * le2a = new QLineEdit(rootDataPath, &dialog);
  // le2a->setReadOnly(true);
  // layout->addWidget(le2a, rowID, 1, 1, 3);

  //------- get harddisk space;
  rowID ++;
  QStorageInfo storage = QStorageInfo::root();
  qint64 availableSpace = storage.bytesAvailable();

  QLabel * lbDiskSpace = new QLabel("Disk space avalible ", &dialog);
  lbDiskSpace->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(lbDiskSpace, rowID, 0);

  QLineEdit * leDiskSpace = new QLineEdit(QString::number(availableSpace/1024./1024./1024.) + " [GB]", &dialog);
  leDiskSpace->setReadOnly(true);
  layout->addWidget(leDiskSpace, rowID, 1, 1, 3);


  //*---------- get git branch
  isGitExist = false;
  QProcess git;
  git.setWorkingDirectory(analysisPath);
  git.start("git", QStringList() << "fetch");
  git.waitForFinished();
  git.start("git", QStringList() << "branch" << "-a");
  git.waitForFinished();

  QByteArray output = git.readAllStandardOutput();
  existGitBranches = (QString::fromLocal8Bit(output)).split("\n");
  existGitBranches.removeAll("");

  //qDebug() << branches;

  if( existGitBranches.size() == 0) {
    isGitExist = false;
  }else{
    isGitExist = true;
  }

  QString presentBranch;
  unsigned short bID = 0; // id of the present branch
  for( unsigned short i = 0; i < existGitBranches.size(); i++){
    if( existGitBranches[i].indexOf("*") != -1 ){
      presentBranch = existGitBranches[i].remove("*").remove(" ");
      bID = i;
      break;
    }
  }

  //*----------- check git branch is clean for git exist
  bool isCleanGit = false;
  if( isGitExist ){
    git.start("git", QStringList() << "status" << "--porcelain" << "--untracked-files=no");
    git.waitForFinished();
    output = git.readAllStandardOutput();
    if( (QString::fromLocal8Bit(output)).isEmpty() ) isCleanGit = true;
  }

  //------- present git branch
  rowID ++;
  QLabel * l3 = new QLabel("Present Git Branches ", &dialog);
  l3->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(l3, rowID, 0);

  QLineEdit * le3 = new QLineEdit(presentBranch, &dialog);

  if( isGitExist == false ) {
    le3->setText("No git repository!!!");
    le3->setStyleSheet("color: red;");
  }
  le3->setReadOnly(true);
  layout->addWidget(le3, rowID, 1, 1, 3);

  //------- add a separator
  rowID ++;
  QFrame * line = new QFrame;
  line->setFrameShape(QFrame::HLine);
  line->setFrameShadow(QFrame::Sunken);

  layout->addWidget(line, rowID, 0, 1, 4);

  //------- use git checkbox
  rowID ++;
  QCheckBox * cbUseGit = new QCheckBox("Use Git", &dialog);
  cbUseGit->setChecked(true);
  useGit = true;
  layout->addWidget(cbUseGit, rowID, 1);
  connect(cbUseGit, &QCheckBox::clicked, this, [=](){this->useGit = cbUseGit->isChecked();});

  //------- display git cleanness
  if( isGitExist ){
    if ( !isCleanGit){  
      QLabel * lCleanGit = new QLabel("Git not CLEAN!!! Nothing can be done.", &dialog);
      lCleanGit->setStyleSheet("color: red;");
      layout->addWidget(lCleanGit, rowID, 2, 1, 2);
    }
  }

  //------- show list of exisiting git repository
  rowID ++;
  QLabel * l4 = new QLabel("Existing Git Branches ", &dialog);
  l4->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(l4, rowID, 0);

  QComboBox * cb = new QComboBox(&dialog);
  layout->addWidget(cb, rowID, 1, 1, 2);

  QPushButton *bnChangeBranch = new QPushButton("Change", &dialog);
  layout->addWidget(bnChangeBranch, rowID, 3);
  bnChangeBranch->setAutoDefault(false);

  connect(bnChangeBranch, &QPushButton::clicked, this, [=](){ this->ChangeExperiment(cb->currentText());  });
  connect(bnChangeBranch, &QPushButton::clicked, &dialog, &QDialog::accept);

  if( isGitExist == false ){
    cb->setEnabled(false);
    bnChangeBranch->setEnabled(false);
  }else{
    for( int i = 0; i < existGitBranches.size(); i++){
      if( i == bID ) continue;
      if( existGitBranches[i].contains("HEAD")) continue;
      if( existGitBranches[i].contains(presentBranch)) continue;
      cb->addItem(existGitBranches[i].remove(" "));
    }
    if ( cb->count() == 0) {
      cb->setEnabled(false);
      cb->addItem("no other branch");
      bnChangeBranch->setEnabled(false);
    }
  }

  connect(cbUseGit, &QCheckBox::clicked, this, [=](){
    if( cb->count() > 1 ) {
      cb->setEnabled(cbUseGit->isChecked());
      bnChangeBranch->setEnabled(cbUseGit->isChecked());
    }
  });
  
  //------- type existing or new experiment
  rowID ++;
  QLabel * lNewExp = new QLabel("New Exp Name ", &dialog);
  lNewExp->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(lNewExp, rowID, 0);

  QLineEdit * newExp = new QLineEdit("type and Enter", &dialog);
  layout->addWidget(newExp, rowID, 1, 1, 2);
  //newExp->setFocus();

  QPushButton *bnCreateNewExp = new QPushButton("Create", &dialog);
  layout->addWidget(bnCreateNewExp, rowID, 3);
  bnCreateNewExp->setEnabled(false);
  bnCreateNewExp->setAutoDefault(false);
  
  connect(newExp, &QLineEdit::textChanged, this, [=](){
    newExp->setStyleSheet("color : blue;"); 
    if( newExp->text() == "") bnCreateNewExp->setEnabled(false);
  });

  connect(newExp, &QLineEdit::returnPressed, this, [=](){ 
    if( newExp->text() != "") { 
      newExp->setStyleSheet(""); 
      bnCreateNewExp->setEnabled(true);
    }

  });
  
  connect(bnCreateNewExp, &QPushButton::clicked, this, [=](){ this->CreateNewExperiment(newExp->text());});
  connect(bnCreateNewExp, &QPushButton::clicked, &dialog, &QDialog::accept);

  //----- diable all possible actions
  if( isGitExist){
    if ( !isCleanGit ){
      cbUseGit->setEnabled(false);
      cb->setEnabled(false);
      bnChangeBranch->setEnabled(false);
      newExp->setEnabled(false);
      bnCreateNewExp->setEnabled(false);
    }
  }
  //--------- cancel
  rowID ++;
  QPushButton *bnCancel = new QPushButton("Cancel/Exit", &dialog);
  bnCancel->setAutoDefault(false);
  layout->addWidget(bnCancel, rowID, 0, 1, 4);
  connect(bnCancel, &QPushButton::clicked, this, [=](){this->LogMsg("Cancel <b>New/Change/Reload Exp</b>");});
  connect(bnCancel, &QPushButton::clicked, &dialog, &QDialog::reject);

  layout->setRowStretch(0, 1);
  for( int i = 1; i < rowID; i++) layout->setRowStretch(i, 2);

  LoadExpNameSh();

  dialog.exec();

}
 
bool MainWindow::LoadExpNameSh(){
  //this method set the analysis setting ann symbloic link to raw data
  //ONLY load file, not check the git

  if( rawDataPath == "") return false;

  QString settingFile = rawDataPath + "/expName.sh";

  LogMsg("Loading <b>" + settingFile + "</b> for Experiment.");

  QFile file(settingFile);
  if( !file.open(QIODevice::Text | QIODevice::ReadOnly) ) {
    LogMsg("<b>" + settingFile + "</b> not found. Create one.");
    // LogMsg("Please Open the <font style=\"color : red;\">New/Change/Reload Exp</font>");
    runID = -1;
    elog->SetID(0);
    //bnOpenDigitizers->setEnabled(false);
    //leExpName->setText("no expName found.");

    WriteExpNameSh();
    
    // return false;
  }

  QTextStream in(&file);
  QString line = in.readLine();

  int count = 0;
  while( !line.isNull()){

    int index = line.indexOf("=");
    QString haha = line.mid(index+1).remove(" ").remove("\"");

    //qDebug() << haha;

    switch (count){
      case 0 : expName = haha; break;
      // case 1 : masterExpDataPath = haha; break;
      case 1 : runID = haha.toInt(); break;
      case 2 : elog->SetID(haha.toInt()); break;
    }

    count ++;
    line = in.readLine();
  }

  // rawDataPath = masterExpDataPath + "/" + expName + "/data_raw/";
  // rootDataPath = masterExpDataPath + "/" + expName + "/root_data/";

  // leRawDataPath->setText(rawDataPath);
  leExpName->setText(expName);
  leRunID->setText(QString::number(runID));

  return true;

}

void MainWindow::WriteExpNameSh(){

  QDir dir(rawDataPath);
  if( !dir.exists() ) dir.mkpath(".");

  //----- create the expName.sh
  QFile file2(rawDataPath + "/expName.sh");
  
  file2.open(QIODevice::Text | QIODevice::WriteOnly);
  file2.write(("expName="+ expName + "\n").toStdString().c_str());
  // file2.write(("ExpDataPath="+ masterExpDataPath + "\n").toStdString().c_str());
  file2.write(("runID="+std::to_string(runID)+"\n").c_str());
  file2.write(("elogID="+std::to_string(elog->GetID())+"\n").c_str());
  file2.write("#------------end of file.");
  file2.close();
  LogMsg("Saved expName.sh to <b>"+ rawDataPath + "/expName.sh</b>.");

}

void MainWindow::CreateNewExperiment(const QString newExpName){
  
  QString why;
  if( !CheckExpName(newExpName, why) ){
    LogMsg("<font style=\"color : red;\">Experiment name <b>" + newExpName.toHtmlEscaped() + "</b> not accepted: " + why + "</font>");
    return;
  }

  if( newExpName == expName ){
    LogMsg("Already at this branch.");
    return; 
  }

  //Check if newExpName already exist, if exist, go to run ChanegExperiment()
  for( int i = 0; i < existGitBranches.size(); i++){
    if( existGitBranches[i].contains("HEAD")) continue;

    if( existGitBranches[i] == newExpName ) {
      ChangeExperiment(newExpName);
      return;
    }
  }


  LogMsg("======================================");
  LogMsg("Creating new Exp. : <font style=\"color: red;\">" + newExpName + "</font>");

  expName = newExpName;
  runID = -1;
  elog->SetID(0);

  expDataPath = masterExpDataPath + "/" + expName;
  OpenLogFile();   /// P36: the log file follows the experiment
  rawDataPath = expDataPath + "/data_raw/";
  rootDataPath = expDataPath + "/root_data/";

  QString pcName = qEnvironmentVariable("PCName");
  if( pcName == "solaris-daq" ){
    LogMsg("This is SOLARIS DAQ....");
    rawDataPath = expDataPath + "/";
    LogMsg("Raw Data Path : " + rawDataPath);
    rootDataPath = "/mnt/data1/" + expName + "/";
    LogMsg("Root Data Path : " + rootDataPath);
  }

  CreateRawDataFolder();
  WriteExpNameSh();

  //@----- git must be clean
  //----- creat new git branch
  if( useGit ){
    QProcess git;
    git.setWorkingDirectory(analysisPath);
    if( !isGitExist){
      git.start("git", QStringList() << "init" << "-b" << newExpName);
      git.waitForFinished();

      LogMsg("Initialzed a git repositiory with branch name <b>" + newExpName + "</b>");
    }else{
      git.start("git", QStringList() << "checkout" << "-b" << newExpName);
      git.waitForFinished();

      LogMsg("Creat name branch : <b>" + newExpName + "</b>");
    }
  }

  //check if .gitignore exist
  QFile gitIgnore(analysisPath + "/.gitignore");
  if( !gitIgnore.exists() ) {
    if( gitIgnore.open(QIODevice::Text | QIODevice::WriteOnly) ){
      gitIgnore.write("data_raw\n");
      gitIgnore.write("root_data\n");
      gitIgnore.write("*.root\n");
      gitIgnore.write("*.d\n");
      gitIgnore.write("*.so\n");
      gitIgnore.close();
    }
  }

  //----- create git branch
  if( useGit ){
    QProcess git;
    git.setWorkingDirectory(analysisPath);
    git.start("git", QStringList() << "add" << "-A");
    git.waitForFinished();
    
    git.start("git", QStringList() << "commit" << "--allow-empty" << "-m" << "initial commit.");
    git.waitForFinished();

    LogMsg("Commit branch : <b>" + expName + "</b> as \"initial commit\"");

    //check if remote exist, if exist, push to remote
    git.start("git", QStringList() << "remote" );
    git.waitForFinished();

    QString haha = QString::fromLocal8Bit(git.readAllStandardOutput());

    if( haha != ""){
      git.start("git", QStringList() << "push" << "--set-upstream" << haha.remove('\n') << expName);
      git.waitForFinished();

      qDebug() << QString::fromLocal8Bit(git.readAllStandardOutput());
      LogMsg("Pushed new branch : <b>" + expName + "</b> to remote repositiory.");
    }

  }

  //TODO is there anyway to create a new elog ?? direct edit the config.cfg??
  //SetupElog();
  logMsgHTMLMode = true;
  LogMsg("<font style=\"color red;\"> !!!! Please Create a new Elog with name <b>" + GetElogName() + "</b>. </font>");

  // expDataPath = masterExpDataPath + "/" + newExpName;
  // rawDataPath = expDataPath + "/data_raw/"; 
  // rootDataPath = expDataPath + "/root_data/"; 

  // CreateRawDataFolder();
  CreateDataSymbolicLink();

  leRawDataPath->setText(rawDataPath);
  leExpName->setText(expName);
  leRunID->setText(QString::number(runID));

  SaveProgramSettings();

  bnOpenDigitizers->setEnabled(true);
  bnOpenDigitizers->setStyleSheet("color:red;");

  if( influx ){
    influx->ClearDataPointsBuffer();
    startComment = "New experiment [" + expName + "] was created.";
    influx->AddDataPoint(RunIDLine(false, runID, expName, startComment));
    influx->WriteData(DatabaseName.toStdString());
  }

}

void MainWindow::ChangeExperiment(const QString newExpName){

  expName = newExpName;
  if( newExpName.contains("remotes")){
    QStringList haha = newExpName.split('/');
    expName = haha.last();
  }

  //@---- git must exist.
  QProcess git;
  git.setWorkingDirectory(analysisPath);
  git.start("git", QStringList() << "checkout" << expName);
  git.waitForFinished();


  LogMsg("=============================================");
  LogMsg("Swicted to branch : <b>" + expName + "</b>");

  expDataPath = masterExpDataPath + "/" + newExpName;
  OpenLogFile();   /// P36: the log file follows the experiment
  rawDataPath = expDataPath + "/data_raw/"; 
  rootDataPath = expDataPath + "/root_data/"; 

  CreateRawDataFolder();
  CreateDataSymbolicLink();
  SaveProgramSettings();
  LoadExpNameSh();

  if( influx ){
    influx->ClearDataPointsBuffer();
    startComment = "Switched to experiment [" + expName + "].";
    influx->AddDataPoint(RunIDLine(false, runID, expName, startComment));
    influx->WriteData(DatabaseName.toStdString());
  }

}

void MainWindow::CreateFolder(QString path, QString AdditionalMsg){

  QDir dir(path);
  if( !dir.exists()){
    if( dir.mkpath(path)){
      LogMsg("Created folder <b>" + path + "</b> " + AdditionalMsg );
    }else{
      LogMsg("Folder \"<font style=\"color:red;\"><b>" + path + "</b>\" cannot be created. Access right problem? </font>" );
    }
  }else{
      LogMsg("Folder \"<b>" + path + "</b>\" already exist." );
  }

}

void MainWindow::CreateRawDataFolder(){

  //----- create data folder
  CreateFolder(rawDataPath, "for storing raw data.");

  //----- create root data folder
  CreateFolder(rootDataPath, "for storing root file.");

  //----- create analysis Folder
  if( !analysisPath.isEmpty() ){
    CreateFolder(analysisPath, "for analysis.");
  }

}

void MainWindow::CreateDataSymbolicLink(){
  QString linkName = analysisPath + "/data_raw";
  QFile file;

  if( file.exists(linkName)) {
    file.remove(linkName);
    LogMsg("removing existing Link");
  }

  if (file.link(rawDataPath, linkName)) {
    LogMsg("Symbolic link  <b>" + linkName +"</b> -> " + rawDataPath + " created.");
  } else {
    LogMsg("<font style=\"color:red;\">Symbolic link  <b>" + linkName +"</b> -> " + rawDataPath + " cannot be created. </font>");
  }

  linkName = analysisPath + "/root_data";
  if( file.exists(linkName)) {
    file.remove(linkName);
    LogMsg("removing existing Link");
  }

  if (file.link(rootDataPath, linkName)) {
    LogMsg("Symbolic link  <b>" + linkName +"</b> -> " + rootDataPath + " created.");
  } else {
    LogMsg("<font style=\"color:red;\">Symbolic link  <b>" + linkName +"</b> -> " + rootDataPath + " cannot be created. </font>");
  }


}

//*###################################################################### 
//*###################################################################### Single Spectrum
void MainWindow::OpenAnalyzer(){
  /// Unlike OpenSingleHistograms, never construct here: the button is only enabled once
  /// OpenDigitizers() has made one, so a null pointer means the boards are not ready --
  /// or that we are in broker mode, where there is deliberately no analyzer at all.
  if( analyzer == nullptr ) return;
  analyzer->show();
  analyzer->activateWindow();
}

void MainWindow::OpenSingleHistograms(){

  if( singleHistograms == nullptr ) {
    singleHistograms = new SingleHistograms(digiManager, nDigi, rawDataPath);
    singleHistograms->show();
  }else{
    singleHistograms->show();
    singleHistograms->activateWindow();
    singleHistograms->LoadSetting();
  }
}


//*###################################################################### 
//*###################################################################### log msg and others

void MainWindow::LogMsg(QString msg){

    QString outputStr = QStringLiteral("[%1] %2").arg(QDateTime::currentDateTime().toString("MM.dd hh:mm:ss"), msg);
    if( logMsgHTMLMode ){ 
      logInfo->appendHtml(outputStr);
    }else{
      logInfo->appendPlainText(outputStr);
    }
    QScrollBar *v = logInfo->verticalScrollBar();
    v->setValue(v->maximum());
    //qDebug() << msg;
    logInfo->repaint();

    if( logFile ){
      /// the file gets the text as shown on screen, without the HTML tags
      const QString line = logMsgHTMLMode ? QTextDocumentFragment::fromHtml(outputStr).toPlainText() : outputStr;
      logFile->write((line + "\n").toUtf8());
      logFile->flush();
    }
}

void MainWindow::OpenLogFile(){
  if( expDataPath.isEmpty() ) return;

  const QString logDir = expDataPath + "/Logs/";
  if( logFile && QFileInfo(logFile->fileName()).absolutePath() == QFileInfo(logDir).absolutePath() ) return;

  const bool firstFile = (logFile == nullptr);
  if( !firstFile ){
    LogMsg("Log continues in " + logDir);
    CloseLogFile();
  }

  QDir dir(logDir);
  if( !dir.exists() && !dir.mkpath(".") ){
    LogMsg("<font style=\"color : red;\">Cannot create <b>" + logDir + "</b>. The log is not saved to a file.</font>");
    return;
  }

  QFile * file = new QFile(logDir + "Log_" + QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss") + ".dat");
  if( !file->open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text) ){
    LogMsg("<font style=\"color : red;\">Cannot open <b>" + file->fileName() + "</b>. The log is not saved to a file.</font>");
    delete file;
    return;
  }

  if( firstFile ){
    /// everything logged before the experiment path existed (program settings, the welcome line)
    file->write((logInfo->toPlainText() + "\n").toUtf8());
  }else{
    file->write(QString("[%1] Log continued from the previous experiment.\n")
                .arg(QDateTime::currentDateTime().toString("MM.dd hh:mm:ss")).toUtf8());
  }
  file->flush();
  logFile = file;

  LogMsg("Log file : <b>" + logFile->fileName() + "</b>");
}

void MainWindow::CloseLogFile(){
  if( !logFile ) return;
  printf("-------- close log file %s\n", logFile->fileName().toStdString().c_str());
  logFile->close();
  delete logFile;
  logFile = nullptr;
}

/// For the long tail of a bulk change: on screen a summary, in the file every line.
void MainWindow::LogToFileOnly(const QString & plainText){
  if( !logFile ) return;
  logFile->write(QString("[%1] %2\n").arg(QDateTime::currentDateTime().toString("MM.dd hh:mm:ss"), plainText).toUtf8());
  logFile->flush();
}

/// Renders one changeLogger delivery. See Digitizer2Gen::changeLogger for what a delivery means:
/// a single write (empty title) or the end of a ChangeGroup.
void MainWindow::LogSettingChanges(unsigned int serialNumber, const QString & title, const std::vector<SettingChange> & changes){
  if( changes.empty() ) return;

  const QString digiStr = "Digi-" + QString::number(serialNumber);

  /// "Digi-32575 | ChThreshold, CH:5 : 200 -> 300 |OK."
  auto Line = [&](const SettingChange & c, bool html){
    auto V = [&](const std::string & s){
      const QString q = s.empty() ? QString("(none)") : QString::fromStdString(s);
      return html ? q.toHtmlEscaped() : q;
    };
    QString str = digiStr + " | " + QString::fromStdString(c.para);
    if( !c.where.empty() ) str += ", " + QString::fromStdString(c.where);
    str += " : " + V(c.oldValue) + (html ? " -&gt; " : " -> ") + V(c.newValue);
    if( c.ok ) return str + " |OK.";
    str += " |Fail" + (c.why.empty() ? QString(".") : ": " + V(c.why));
    return html ? "<font style=\"color : red;\">" + str + "</font>" : str;
  };

  if( title.isEmpty() ){
    for( const SettingChange & c : changes ) LogMsg(Line(c, true));
    return;
  }

  int nFail = 0;
  for( const SettingChange & c : changes ) if( !c.ok ) nFail++;
  const int nOK = (int) changes.size() - nFail;

  QString head = digiStr + " | " + title.toHtmlEscaped() + " : " + QString::number(nOK) + " setting(s) changed";
  if( nFail > 0 ) head += ", <font style=\"color : red;\">" + QString::number(nFail) + " failed</font>";

  /// a short list goes on screen; a long one (a settings file, program defaults) only to the file
  const bool listOnScreen = ( changes.size() <= 10 || !logFile );
  if( !listOnScreen ) head += " (the list is in the log file)";
  LogMsg(head);

  for( const SettingChange & c : changes ){
    if( listOnScreen || !c.ok ) LogMsg(Line(c, true));
    else                        LogToFileOnly("    " + Line(c, false));
  }
}

/// LogMsg, painted at once. For a message followed by blocking work on the GUI thread (opening
/// boards, loading settings, the stop drain), which would otherwise appear only after that work.
void MainWindow::LogMsgNow(QString msg){
  LogMsg(msg);
  logInfo->repaint();
}

/// The version from the last CheckInfluxVersion() as text, or why there is none.
QString MainWindow::InfluxVersionText(const InfluxDB * db) const{
  if( db->GetVersionNo() > 0 ) return QString::fromStdString(db->GetVersionString());
  if( db->GetRespondCode() == 401 ) return DatabaseToken.isEmpty() ? "unknown (needs a token)"
                                                                   : "unknown (token refused)";
  return "unknown (HTTP " + QString::number(db->GetRespondCode()) + ", no version given)";
}

/// Asks the database server for its version and logs it. Its own short-lived connection, so the
/// one the DAQ writes with (influx) is not touched. Blocks for at most the curl timeout (3 s).
void MainWindow::LogInfluxVersion(){
  if( DatabaseIP.isEmpty() ) return;

  InfluxDB probe(DatabaseIP.toStdString(), false);
  probe.SetToken(DatabaseToken.toStdString());

  if( !probe.TestingConnection() ){
    LogMsgNow("<font style=\"color : red;\">InfluxDB <b>" + DatabaseIP + "</b> is not reachable.</font>");
    return;
  }

  QString msg = "InfluxDB <b>" + DatabaseIP + "</b> : version " + InfluxVersionText(&probe);
  if( !influx ) msg += " <font style=\"color : red;\">(not in use, see the database setup messages)</font>";
  LogMsgNow(msg);
}

void MainWindow::SetupInflux(){
  if( influx ) {
    delete influx;
    influx = NULL;
  }

  /// Every exit of this function must run it, and that is NOT decoration: this function DELETES
  /// and rebuilds the singleton, and SingleHistograms now caches the pointer (P22 -- it forwards
  /// it to the monitor, which writes a batch per tick). A window that keeps the old pointer after
  /// an early return is holding freed memory, and the next tick writes through it. master hit
  /// exactly this and its comment on NotifyWindows is the record of it.
  ///
  /// The windows' contract is "null / unset = disable the output UI", so failures must be
  /// announced too -- a silent no-notify leaves a checkbox that looks enabled and does nothing.
  /// singleHistograms is created lazily (OpenSingleHistograms) and SetupInflux runs first at
  /// startup, hence the null guard rather than an assumption.
  auto NotifyWindows = [this](){
    if( singleHistograms ) singleHistograms->SetInflux(influx, DatabaseName);
    if( analyzer ){
      if( influx ) analyzer->SetInflux(DatabaseIP, DatabaseToken, DatabaseName);
      else         analyzer->SetInflux(QString(), QString(), QString());   // unhealthy: the checkbox self-disables
    }
  };

  if( DatabaseIP.isEmpty() || DatabaseName.isEmpty() ){
    LogMsg("No Database IP or Name. No database will be used.");
    NotifyWindows();
    return;
  }

  if( DatabaseIP != ""){
    influx = new InfluxDB(DatabaseIP.toStdString(), false);
    /// before the version check: InfluxDB 3 does not tell its version without the token
    influx->SetToken(DatabaseToken.toStdString());

    if( influx->TestingConnection() ){

      LogMsg("<font style=\"color : green;\"> InfluxDB URL (<b>"+ DatabaseIP + "</b>) is Valid. Version : " + InfluxVersionText(influx) + " </font>");

      /// 401 with no token is InfluxDB 3 (it refuses /ping without one)
      if( DatabaseToken.isEmpty() && (influx->GetVersionNo() > 1 || influx->GetRespondCode() == 401) ) {
        LogMsg("<font style=\"color : red;\">A Token is required for accessing the database.</font>");
        delete influx;
        influx = nullptr;
        NotifyWindows();
        return;
      }
      
      //==== chck database exist
      LogMsg("List of database:");
      auto ReadDatabaseList = [&]() -> bool {   // true = the database is in the list
        influx->CheckDatabases();
        std::vector<std::string> databaseList = influx->GetDatabaseList();
        bool found = false;
        for( int i = 0; i < (int) databaseList.size(); i++){
          if( databaseList[i] == DatabaseName.toStdString() ) found = true;
          LogMsg(QString::number(i) + "|" + QString::fromStdString(databaseList[i]));
        }
        return found;
      };
      bool foundDatabase = ReadDatabaseList();
      /// only a list the server really gave counts as "not there": an empty list from a refused
      /// request (wrong token, ...) says nothing about whether the database exists
      const bool listRead = influx->GetRespondCode() >= 200 && influx->GetRespondCode() < 300;

      if( !foundDatabase && !listRead ){
        LogMsg("<font style=\"color : red;\">Cannot read the database list (HTTP " + QString::number(influx->GetRespondCode()) + ").</font>");
      }else if( !foundDatabase ){
        /// SetupInflux runs at startup and after Program Settings OK, never during a run
        const QString question = "Database \"" + DatabaseName + "\" does not exist on InfluxDB "
                               + QString::fromStdString(influx->GetVersionString()) + " at " + DatabaseIP + ".\n\nCreate it?";
        if( QMessageBox::question(this, "InfluxDB database not found", question,
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes ){
          std::string error;
          if( influx->CreateDatabase(DatabaseName.toStdString(), error) ){
            LogMsg("Created database <b>" + DatabaseName.toHtmlEscaped() + "</b>.");
            LogMsg("List of database:");
            foundDatabase = ReadDatabaseList();
          }else{
            LogMsg("<font style=\"color : red;\">Cannot create database <b>" + DatabaseName.toHtmlEscaped() + "</b>: "
                   + QString::fromStdString(error).toHtmlEscaped() + "</font>");
          }
        }
      }

      if( foundDatabase ){
        LogMsg("<font style=\"color : green;\"> Database <b>" + DatabaseName + "</b> found.");

        influx->AddDataPoint("ProgramStart value=1");
        influx->WriteData(DatabaseName.toStdString());
        influx->ClearDataPointsBuffer();
        if( influx->IsWriteOK() ){
          LogMsg("<font style=\"color : green;\">test write database OK.</font>");
        }else{
          LogMsg("<font style=\"color : red;\">test write database FAIL (HTTP " + QString::number(influx->GetRespondCode()) + ").</font>");
        }

      }else{
        LogMsg("<font style=\"color : red;\"> Database <b>" + DatabaseName + "</b> NOT found.");
        delete influx;
        influx = NULL;
      }

    }else{
      LogMsg("<font style=\"color : red;\"> InfluxDB URL (<b>"+ DatabaseIP + "</b>) is NOT Valid </font>");
      delete influx;
      influx = NULL;
    }
  }else{
    LogMsg("No database is provided.");
  }

  /// the remaining exits all fall through to here: success, database NOT found, URL not valid,
  /// and "no database provided". Notifying once at the end covers all four, and `influx` is
  /// already correct (nullified by each failure branch above) by the time control reaches here.
  NotifyWindows();
}

/// Logs the elog server's and the local elog client's versions. At most ~3 s for the server
/// (curl timeout) and 2 s for the client.
void MainWindow::LogElogVersion(){
  if( ElogIP.isEmpty() ) return;

  elog->SetServer(ElogIP, ElogPort, ElogUseSSL);   // the settings may have changed since SetupElog()
  const QString where  = ElogIP + ":" + (ElogPort.isEmpty() ? defaultElogPort : ElogPort) + (ElogUseSSL ? " (SSL)" : " (no SSL)");
  const QString client = Elog::ClientVersion();
  const QString clientText = client.isEmpty() ? "<font style=\"color : red;\">elog client not found</font>"
                                              : "client " + client;

  long code = 0;
  const QString server = elog->ServerVersion(&code);
  if( !server.isEmpty() ){
    LogMsgNow("Elog <b>" + where + "</b> : server " + server + ", " + clientText);
  }else if( code == 0 ){
    LogMsgNow("<font style=\"color : red;\">Elog <b>" + where + "</b> is not reachable</font> (check the port and the SSL setting), " + clientText);
  }else{
    LogMsgNow("Elog <b>" + where + "</b> answered (HTTP " + QString::number(code) + ") but gave no version, " + clientText);
  }
}

void MainWindow::SetupElog(){

  elog->SetServer(ElogIP, ElogPort, ElogUseSSL);
  elog->SetAuth(ElogUser, ElogPWD);
  elog->SetLogbook(GetElogName());

  elog->Check();

}

void MainWindow::WriteElog(QString htmlText, QString subject, QString category, int runNumber){

  elog->SetLogbook(GetElogName()); // expName can change without passing by the Program Settings
  elog->Write(htmlText, subject, category, runNumber);

}

void MainWindow::AppendElog(QString appendHtmlText, int screenID){

  QString attachmentPath = "";

  if( screenID >= 0 ){

    //TODO =========== chrome windowID

    QScreen * screen = QGuiApplication::primaryScreen();
    if( screen ){
      QPixmap screenshot = screen->grabWindow(screenID);
      attachmentPath = "screenshot.png";
      screenshot.save(attachmentPath);
    }
  }

  //TODO ========= add elog bash script to tell mac, capture screenshot and send it back.

  elog->SetLogbook(GetElogName());
  elog->Append(appendHtmlText, attachmentPath);

}

//^#===================================================== elog template

/// 1234567 -> "1.18 MB"
static QString FormatFileSize(uint64_t byte){
  if( byte >= 1024ULL*1024*1024 ) return QString::number(byte/1024./1024./1024., 'f', 2) + " GB";
  if( byte >= 1024ULL*1024      ) return QString::number(byte/1024./1024., 'f', 2) + " MB";
  if( byte >= 1024ULL           ) return QString::number(byte/1024., 'f', 2) + " kB";
  return QString::number(byte) + " B";
}

QString MainWindow::BuildElogMsg(ElogSection sec, QString * subject, QString * category){

  const bool isStartRun = (sec == ElogSection::StartRun);

  const QString startTimeStr = runStartDateTime.isValid() ? runStartDateTime.toString("yyyy.MM.dd hh:mm:ss") : "";
  const QString stopTimeStr  = runStopDateTime.isValid()  ? runStopDateTime.toString("yyyy.MM.dd hh:mm:ss")  : "";

  if( subject  ) *subject  = isStartRun ? ("Run-" + runIDStr) : QString();
  if( category ) *category = isStartRun ? QString("Run") : QString();

  /// what SOLARIS DAQ posted before elog.template existed. Used when the file is
  /// missing or broken, so a bad template can never stop a run from being logged.
  auto builtIn = [&]() -> QString {
    if( isStartRun ){
      return "=============== Run-" + runIDStr + "<br />"
           + startTimeStr + "<br />"
           + "comment : " + startComment + "<br />"
           + "----------------------------------------------";
    }
    QString msg = stopTimeStr + "<br />";
    for( int i = 0; i < nDigi; i++){
      if( digiManager->IsDummy(i) ) continue;
      msg += "FileSize ("+ QString::number(digiManager->GetSerialNumber(i)) +"): "
           + QString::number(digiManager->GetTotalFileSize(i)/1024./1024.) + " MB <br />";
    }
    msg += "comment : " + stopComment + "<br />"
        + "======================";
    return msg;
  };

  const QString path = programPath + "/" + defaultElogTemplateFileName;

  if( !elogTemplate->Load(path) ){
    LogMsg("<font style=\"color : red;\">Elog template: " + elogTemplate->GetErrorMsg().toHtmlEscaped() + ". Using the built-in text.</font>");
    return builtIn();
  }

  if( !elogTemplate->Has(sec) ){
    LogMsg("<font style=\"color : red;\">Elog template: no \"#=== " + QString(isStartRun ? "start Run" : "stop Run")
           + "\" section in " + path.toHtmlEscaped() + ". Using the built-in text.</font>");
    return builtIn();
  }

  //-------- run wide numbers
  uint64_t totalFileSize = 0;
  int      totalNumberOfFile = 0;
  int      nBoardValid = 0;
  for( int i = 0; i < nDigi; i++){
    if( digiManager->IsDummy(i) ) continue;
    totalFileSize     += digiManager->GetTotalFileSize(i);
    totalNumberOfFile += digiManager->GetOutFileIndex(i) + 1;
    nBoardValid ++;
  }

  QString duration = "";
  if( runStartDateTime.isValid() && runStopDateTime.isValid() ){
    const qint64 sec = runStartDateTime.secsTo(runStopDateTime);
    duration = QString("%1:%2:%3").arg(sec/3600, 2, 10, QChar('0'))
                                  .arg((sec/60)%60, 2, 10, QChar('0'))
                                  .arg(sec%60, 2, 10, QChar('0'));
  }

  elogTemplate->ClearVars();
  elogTemplate->SetVar("ExpName"           , expName);
  elogTemplate->SetVar("ElogName"          , GetElogName());
  elogTemplate->SetVar("RunID"             , runID);
  elogTemplate->SetVar("RunIDStr"          , runIDStr);
  elogTemplate->SetVar("StartTime"         , startTimeStr);
  elogTemplate->SetVar("StopTime"          , stopTimeStr);
  elogTemplate->SetVar("Duration"          , duration);
  elogTemplate->SetVar("StartComment"      , startComment);
  elogTemplate->SetVar("StopComment"       , stopComment);
  elogTemplate->SetVar("RunComment"        , isStartRun ? startComment : stopComment);
  /// The same text stopComment already carries, offered on a line of its own for templates that
  /// want to see it without parsing the comment. Never on a start-run entry: a board that has not
  /// run yet cannot have failed to drain, and the previous run's warning must not be blamed on it.
  elogTemplate->SetVar("DrainWarning"      , isStartRun ? QString() : drainWarning);
  elogTemplate->SetVar("FilePath"          , runFolderPath);
  elogTemplate->SetVar("NumberOfFile"      , totalNumberOfFile);
  elogTemplate->SetVar("TotalFileSize"     , FormatFileSize(totalFileSize));
  elogTemplate->SetVar("TotalFileSizeMB"   , QString::number(totalFileSize/1024./1024.));
  elogTemplate->SetVar("TotalFileSizeByte" , QString::number(totalFileSize));
  elogTemplate->SetVar("NumberOfBoard"     , nBoardValid);
  elogTemplate->SetVar("DataFormat"        , cbDataFormat ? cbDataFormat->currentText() : QString());
  elogTemplate->SetVar("AutoRun"           , cbAutoRun ? cbAutoRun->currentText() : QString());
  elogTemplate->SetVar("Now"               , QDateTime::currentDateTime().toString("yyyy.MM.dd hh:mm:ss"));
  elogTemplate->SetVar("Host"              , QSysInfo::machineHostName());

  //-------- the loop bounds
  elogTemplate->nBoard     = [this](){ return (int) nDigi; };
  elogTemplate->boardValid = [this](int bd){ return digiManager && bd >= 0 && bd < nDigi && !digiManager->IsDummy(bd); };
  elogTemplate->nChannel   = [this](int bd){
    if( !digiManager || bd < 0 || bd >= nDigi ) return 0;
    return std::min((int) digiManager->GetNChannels(bd), (int) MaxNumberOfChannel);
  };

  //-------- <Bd:Prop>
  elogTemplate->boardVar = [this](int bd, const QString & prop, bool & ok) -> QString {
    ok = true;
    if( !digiManager || bd < 0 || bd >= nDigi ){ ok = false; return QString(); }

    /// in broker mode each of these is a REQ/REP round trip, so only ask for what the token needs
    if( prop.compare("SN"          , Qt::CaseInsensitive) == 0 ||
        prop.compare("SerialNumber", Qt::CaseInsensitive) == 0 ) return QString::number(digiManager->GetSerialNumber(bd));
    if( prop.compare("Model"       , Qt::CaseInsensitive) == 0 ) return QString::fromStdString(digiManager->GetModelName(bd));
    if( prop.compare("FPGAType"    , Qt::CaseInsensitive) == 0 ) return QString::fromStdString(digiManager->GetFPGAType(bd));
    if( prop.compare("FPGAVer"     , Qt::CaseInsensitive) == 0 ) return QString::number(digiManager->GetFPGAVersion(bd));
    if( prop.compare("NChannel"    , Qt::CaseInsensitive) == 0 ) return QString::number(digiManager->GetNChannels(bd));
    if( prop.compare("FileSize"    , Qt::CaseInsensitive) == 0 ) return FormatFileSize(digiManager->GetTotalFileSize(bd));
    if( prop.compare("FileSizeMB"  , Qt::CaseInsensitive) == 0 ) return QString::number(digiManager->GetTotalFileSize(bd)/1024./1024.);
    if( prop.compare("FileSizeByte", Qt::CaseInsensitive) == 0 ) return QString::number(digiManager->GetTotalFileSize(bd));
    if( prop.compare("NumberOfFile", Qt::CaseInsensitive) == 0 ) return QString::number(digiManager->GetOutFileIndex(bd) + 1);
    if( prop.compare("FileName"    , Qt::CaseInsensitive) == 0 ) return QString::fromStdString(digiManager->GetOutFileName(bd));

    /// any board parameter, from the settings cache, e.g. <Bd:TestPulsePeriod>. The cache lives on
    /// the local Digitizer2Gen in both modes; DigiManager::ReadAllSettings() keeps it in sync when
    /// the GUI is talking to the broker.
    Digitizer2Gen * d = digiManager->GetDigitizer(bd);
    if( !d ){ ok = false; return QString(); }

    bool found = false;
    const QString value = QString::fromStdString(d->GetBoardSettingByName(prop.toStdString(), &found));
    ok = found;
    return value;
  };

  //-------- <Bd:Ch:Prop>
  elogTemplate->chVar = [this](int bd, int ch, const QString & prop, bool & ok) -> QString {
    ok = true;
    if( !digiManager || bd < 0 || bd >= nDigi || ch < 0 || ch >= MaxNumberOfChannel ){ ok = false; return QString(); }

    if( prop.compare("TrigRate"   , Qt::CaseInsensitive) == 0 ||
        prop.compare("SelfTrgRate", Qt::CaseInsensitive) == 0 ) return QString::number(lastTrgRate[bd][ch], 'f', 1);
    if( prop.compare("AcceptRate" , Qt::CaseInsensitive) == 0 ) return QString::number(lastAcceptRate[bd][ch], 'f', 1);
    if( prop.compare("SavedCount" , Qt::CaseInsensitive) == 0 ) return QString::number(oldSavedCount[bd][ch]);
    if( prop.compare("Realtime"   , Qt::CaseInsensitive) == 0 ) return QString::number(oldTimeStamp[bd][ch]/1e9, 'f', 3);

    /// any channel parameter, from the settings cache, e.g. <Bd:Ch:TriggerThreshold>
    Digitizer2Gen * d = digiManager->GetDigitizer(bd);
    if( !d ){ ok = false; return QString(); }

    bool found = false;
    const QString value = QString::fromStdString(d->GetChSettingByName(prop.toStdString(), ch, &found));
    ok = found;
    return value;
  };

  QStringList unresolved;
  const QString msg = elogTemplate->Render(sec, &unresolved);

  if( subject ){
    const QString text = elogTemplate->Subject(sec, &unresolved);
    if( !text.isEmpty() ) *subject = text;
  }
  if( category ){
    const QString text = elogTemplate->Category(sec, &unresolved);
    if( !text.isEmpty() ) *category = text;
  }

  if( !unresolved.isEmpty() ){
    LogMsg("<font style=\"color : red;\">Elog template: unknown variable " +
           ("<" + unresolved.join(">, <") + ">").toHtmlEscaped() + " in " + path.toHtmlEscaped() + "</font>");
  }

  return msg;
}

void MainWindow::WriteRunTimeStampDat(bool isStartRun, QString timeStr){
  
  QString pcName = qEnvironmentVariable("PCName");
  QString data_raw_str = "/data_raw";
  if( pcName == "solaris-daq" ) data_raw_str = "";

  QFile file(masterExpDataPath + "/" + expName + data_raw_str + "/RunTimeStamp.dat");

  if( file.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){

    if( isStartRun ){
      file.write(("Start Run | " + QString::number(runID) + " | " + timeStr + " | " + startComment + "\n").toStdString().c_str());
    }else{
      /// No newline: CloseRunTimeStampRow() terminates this row with the run's outcome, which is
      /// the master-side layout (d1236b7) the files are shared with.
      file.write((" Stop Run | " + QString::number(runID) + " | " + timeStr + " | " + stopComment).toStdString().c_str());
    }

    file.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot write the run record " + file.fileName() + " : " + file.errorString() + "</b></font>");
  }


  QFile fileCSV(masterExpDataPath + "/" + expName + data_raw_str + "/RunTimeStamp.csv");

  if( fileCSV.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){

    QTextStream out(&fileCSV);

    if( isStartRun){
      out << QString::number(runID) + "," + timeStr + "," + startComment;
    }else{
      out << "," + timeStr + "," + stopComment;   // newline comes from CloseRunTimeStampRow()
    }

    fileCSV.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot write the run record " + fileCSV.fileName() + " : " + file.errorString() + "</b></font>");
  }

}

/// Ends the stop-run row begun by WriteRunTimeStampDat(): the .dat gets " | note" (or nothing on a
/// healthy run), the csv gets note as its own trailing FIELD, which is the whole reason the row is
/// written in two steps -- an operator sorts that column to find the runs to distrust.
void MainWindow::CloseRunTimeStampRow(const QString & note){

  QString pcName = qEnvironmentVariable("PCName");
  QString data_raw_str = "/data_raw";
  if( pcName == "solaris-daq" ) data_raw_str = "";

  QFile file(masterExpDataPath + "/" + expName + data_raw_str + "/RunTimeStamp.dat");
  if( file.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){
    file.write((note.isEmpty() ? QString("\n") : " | " + note + "\n").toStdString().c_str());
    file.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot finish the run record " + file.fileName() + " : " + file.errorString() + "</b></font>");
  }

  QFile fileCSV(masterExpDataPath + "/" + expName + data_raw_str + "/RunTimeStamp.csv");
  if( fileCSV.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){
    QTextStream out(&fileCSV);
    out << "," + note + "\n";
    fileCSV.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot finish the run record " + fileCSV.fileName() + " : " + file.errorString() + "</b></font>");
  }

}

void MainWindow::AppendComment(){

  //if Started ACQ, append Comment, if ACQ stopped, disbale

  if( !chkSaveRun->isChecked() ) return;

  QDialog * dOpen = new QDialog(this);
  dOpen->setWindowTitle("Append Run Comment");
  dOpen->setWindowFlags(Qt::Dialog | Qt::WindowTitleHint | Qt::CustomizeWindowHint);
  dOpen->setMinimumWidth(600);
  connect(dOpen, &QDialog::finished, dOpen, &QDialog::deleteLater);

  QGridLayout * vlayout = new QGridLayout(dOpen);
  QLabel *label = new QLabel("Enter Append Run comment for <font style=\"color : red;\">Run-" +  runIDStr + "</font> : ", dOpen);
  QLineEdit *lineEdit = new QLineEdit(dOpen);
  QPushButton *button1 = new QPushButton("OK", dOpen);
  QPushButton *button2 = new QPushButton("Cancel", dOpen);

  vlayout->addWidget(label, 0, 0, 1, 2);
  vlayout->addWidget(lineEdit, 1, 0, 1, 2);
  vlayout->addWidget(button1, 2, 0);
  vlayout->addWidget(button2, 2, 1);

  connect(button1, &QPushButton::clicked, dOpen, &QDialog::accept);
  connect(button2, &QPushButton::clicked, dOpen, &QDialog::reject);
  int result = dOpen->exec();

  if(result == QDialog::Accepted ){
    appendComment = lineEdit->text();
    if( appendComment == "") return;

    appendComment = QDateTime::currentDateTime().toString("[MM.dd hh:mm:ss]") + appendComment;

    AppendElog(appendComment);

    leRunComment->setText("Append Comment: " + appendComment);

    if( influx ){
      influx->ClearDataPointsBuffer();
      influx->AddDataPoint(RunIDLine(true, runID, expName, appendComment));
      influx->WriteData(DatabaseName.toStdString());
    }

  }else{
    return;
  }

}
