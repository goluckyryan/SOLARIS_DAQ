#include "mainwindow.h"

#include <QLabel>
#include <QGridLayout>
#include <QDialog>
#include <QFileDialog>
#include <QStorageInfo>
#include <QMessageBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTextDocumentFragment>
#include <QVariant>
#include <QCoreApplication>
#include <QApplication>
#include <QDateTime>
#include <QProcess>
#include <QScreen>
#include <QIntValidator>


#include <unistd.h>
#include <algorithm>
#include <chrono>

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
/// The texts are made safe by InfluxDB::QuoteField(). Spaces (and the spaces QuoteField makes of
/// line breaks) become '_', so comments read in Grafana as they always have.
static std::string RunIDLine(bool start, int runID, const QString & expName, const QString & comment){
  auto Quoted = [](const QString & text){
    std::string s = InfluxDB::QuoteField(text.toStdString());
    std::replace(s.begin(), s.end(), ' ', '_');
    return s;
  };
  return std::string("RunID,start=") + (start ? "1" : "0") + " value=" + std::to_string(runID)
         + ",expName=" + Quoted(expName) + ",comment=" + Quoted(comment);
}

//------ static memeber
Digitizer2Gen ** MainWindow::digi = nullptr;

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent){

  setWindowTitle("FSU SOLARIS DAQ");
  setGeometry(500, 100, 1000, 1000);
  QIcon icon("SOLARIS_favicon.png");
  setWindowIcon(icon);

  programPath = QDir::currentPath();

  nDigi = 0;
  nDigiConnected = 0;
  digiSetting = nullptr;
  influx = nullptr;
  readDataThread = nullptr;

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
      lastSelfTrgRate[i][ch] = 0;
      lastAcceptedRate[i][ch] = 0;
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

    /// Empty, not null -- these are vectors now. CleanUpScalar() uses emptiness as its
    /// "nothing built yet" test, the way it used to use the null pointer.
    leTriggers.clear();
    leAccepted.clear();
    lbFileSize.clear();

    scalarThread = new TimingThread(); // 2 sec is default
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
    connect(bnCloseDigitizers, &QPushButton::clicked, this, &MainWindow::CloseDigitizers);
  
    bnDigiSettings = new QPushButton("Digitizers Settings", this);
    bnDigiSettings->setEnabled(false);
    connect(bnDigiSettings, &QPushButton::clicked, this, &MainWindow::OpenDigitizersSettings);

    bnSOLSettings = new QPushButton("SOLARIS Settings", this);
    bnSOLSettings->setEnabled(false);
    connect(bnSOLSettings, &QPushButton::clicked, this, &MainWindow::OpenSOLARISpanel);

    bnSyncHelper = new QPushButton("Sync Helper (Not Set)", this);
    bnSyncHelper->setEnabled(false);
    connect(bnSyncHelper, &QPushButton::clicked, this, &MainWindow::OpenSyncHelper);

    bnSingleHistograms = new QPushButton("Single Histograms", this);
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
    cbDataFormat->addItem("Raw", DataFormat::Raw);
    cbDataFormat->setToolTip("Raw saves the undecoded board blob to *.raw (all other formats write *.sol).\n"
                             "Decode it offline with Aux/EventBuilderRaw. Traces follow WaveSaving in the\n"
                             "settings panel. The scope always falls back to \"Everything\" while it runs.");
    cbDataFormat->setCurrentIndex(3);
    cbDataFormat->setEnabled(false);

    bnStartACQ = new QPushButton("Start ACQ", this);
    bnStartACQ->setEnabled(false);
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

      if( !isACQRunning ) SetRunControls(false);   // run stopped by hand: chain is done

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

  /// Every setting change on any board is logged as old -> new. Through invokeMethod so a write
  /// from another thread still logs on the GUI thread (from the GUI thread it runs at once).
  Digitizer2Gen::changeLogger = [this](unsigned int sn, const std::string & title, const std::vector<SettingChange> & changes){
    QMetaObject::invokeMethod(this, [this, sn, t = QString::fromStdString(title), changes](){
      LogSettingChanges(sn, t, changes);
    }, Qt::AutoConnection);
  };

  if( LoadProgramSettings() )  LoadExpNameSh();

}

MainWindow::~MainWindow(){

  printf("- %s\n", __func__);

  LogMsg("Closing SOLARIS DAQ.");
  /// Writes made while closing (the scope restoring its settings, ...) are still logged, so the
  /// logger is unset and the file closed at the very end, below.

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

  printf("-------- delete readData Thread\n");
  /// Once, not once per board, and without the stop-comment dialog: a dialog during destruction
  /// can be cancelled, which would leave the boards armed.
  if( digi && isACQRunning ){
    needManualComment = false;
    StopACQ();
  }
  CloseDigitizers(); // SOlaris panel, digiSetting, scope are also deleted.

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

  /// logInfo is a child widget, alive until after this body, so logging works up to here
  Digitizer2Gen::changeLogger = nullptr;
  CloseLogFile();

  printf("--- end of %s\n", __func__);

}

//*################################################################ 
//*################################################################ ACQ control 
int MainWindow::StartACQ(){

  /// Nothing to start, and digi[] would be dereferenced below. "Close Digitizers" is disabled
  /// for the life of a run chain so no widget path should get here, but that invariant is
  /// spread over several setEnabled() calls -- this is the one place it costs a line to enforce.
  if( digi == nullptr ){
    LogMsg("<font style=\"color: red;\">Digitizers are closed, cannot start a run.</font>");
    return 0;
  }

  ACQStopButtonPressed = false;
  /// this run has not failed to drain yet; without the reset the previous run's warning would
  /// be attributed to this one, in its start-run elog and again in its stop-run record.
  drainWarning.clear();

  //=============== free space on the raw-data disk: a saving run needs at least 10 GB
  /// Checked first, so a refused start burns no run number and asks for no comment. A run that
  /// fills the disk does not stop: every hit after the failed write is dropped (DAQ-log warning
  /// only). Refusing to start below 10 GB is the guard against that.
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
      if( AskRunComment("Start Run Comment",
                        "Enter Run comment for <font style=\"color : red;\">Run-" + runIDStr + "</font> : ",
                        startComment) ){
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
  for( int i = nDigi-1 ; i >= 0; i --){
    if( digi[i]->IsDummy () ) continue;

    oldAcceptedTimeNs[i] = 0; // first scalar tick of the run only takes the baseline
    for( int ch = 0; ch < std::min((int) digi[i]->GetNChannels(), (int) MaxNumberOfChannel); ch ++) {
      oldTimeStamp[i][ch] = 0;
      lastSelfTrgRate[i][ch] = 0;
      lastAcceptedRate[i][ch] = 0;
    }

    int dataFormatID = cbDataFormat->currentData().toInt();
    digi[i]->SetDataFormat(dataFormatID);

    /// Every format: the board statistics need EnStatEvents (see EnsureStatEvents).
    EnsureStatEvents(i);

    if( dataFormatID == DataFormat::Raw ){
      /// WaveSaving is deliberately left alone here -- the blob is written verbatim, so whether it
      /// carries traces is the settings panel's call, not the data format's.
    }else{
      const bool withTrace = (dataFormatID == DataFormat::ALL || dataFormatID == DataFormat::OneTrace);
      const std::string waveSaving = withTrace ? "Always" : "OnRequest";
      /// logged (if it changes anything) with the reason, so a WaveSaving set in the panel that
      /// the run overrides does not change silently
      Digitizer2Gen::ChangeGroup group(digi[i], "Start Run : WaveSaving from the data format");
      digi[i]->WriteValue(PHA::CH::WaveSaving, waveSaving, -1);
    }

    if( chkSaveRun->isChecked() ){

      QString runFolder = rawDataPath + "/";
      if( isSaveSubFolder ) {
        runFolder += "run" + runIDStr + "/";
        CreateFolder(runFolder, "for " + runIDStr);
      }
      runFolderPath = runFolder; /// kept for <FilePath> of the elog template

      //Save setting to raw data with run ID
      QString fileSetting =  runFolder + expName + "_" + runIDStr + "XSetting_" + QString::number(digi[i]->GetSerialNumber()) + ".dat";
      // name should be [ExpName]_[runID]_[digiID]_[digiSerialNumber]_[acculmulate_count].sol
      QString outFileName =  runFolder + expName + "_" 
                                       + runIDStr + "_" 
                                       + QString::number(i).rightJustified(2, '0')  + "_" 
                                       + QString::number(digi[i]->GetSerialNumber());

      digi[i]->SaveSettingsToFile(fileSetting.toStdString().c_str());
      qDebug() << outFileName;
      digi[i]->OpenOutFile(outFileName.toStdString());// overwrite
    }
    digi[i]->StartACQ();

    //TODO ========================== Sync start.
    readDataThread[i]->SetSaveData(chkSaveRun->isChecked());
    readDataThread[i]->start(QThread::HighestPriority);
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
    if( !scalarThread->isRunning() ) scalarThread->start();
  }
  isACQRunning = true;
  lbScalarACQStatus->setText("<font style=\"color: green;\"><b>ACQ On</b></font>");
  scalarOutputInflux = true;

  return 1;

}

void MainWindow::StopACQ(){

  if( !isACQRunning ) return;

  if( chkSaveRun->isChecked() ){
    //============ stop comment
    if( needManualComment ){
      if( AskRunComment("Stop Run Comment",
                        "Enter Run comment for ending <font style=\"color : red;\">Run-" + runIDStr + "</font> : ",
                        stopComment) ){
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
  for( int i = nDigi - 1; i >= 0; i--){
    if( digi[i]->IsDummy () ) continue;
    digi[i]->StopACQ();
  }
  isACQRunning = false;
  lbScalarACQStatus->setText("<font style=\"color: red;\"><b>ACQ Off</b></font>");

  runStopDateTime = QDateTime::currentDateTime();
  QString stopTimeStr = runStopDateTime.toString("yyyy.MM.dd hh:mm:ss");
  scalarOutputInflux = false;

  if( chkSaveRun->isChecked() ){
    LogMsg("===========================  <b><font style=\"color : red;\">Run-" + runIDStr + "</font></b> stopped.");
    LogMsg("<font style=\"color : blue;\">Please wait for collecting all remaining data.</font>");
    /// Here, before the drain, so the stop time and comment survive a crash or a kill during
    /// it. The row is left unterminated; CloseRunTimeStampRow() below finishes it with the
    /// drain outcome. The elog needs the final file sizes, so it is posted down there too.
    WriteRunTimeStampDat(false, stopTimeStr);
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

  if( chkSaveRun->isChecked() ) LogMsgNow("Collecting remaining data from the digitizers... ");
  /// serial numbers of the boards whose tail the drain cap below threw away. Collected so the
  /// loss lands in the run record (elog + RunTimeStamp), not only in this session's log panel.
  QStringList drainFailedSN;
  /// A board whose link died mid-run never returns CAEN_FELib_Stop, so an unbounded wait would freeze
  /// the GUI on "Collecting remaining data...". The cap trades a chance to drain against that freeze.
  ///
  /// The cap is per board, waited one board after another, by design. Only a board whose link
  /// died reaches it (Raw boards end on the Stop Run event, DPP boards on CAEN_FELib_Stop), so a
  /// shared deadline across boards is not wanted here.
  const int drainTimeoutSec = 2;
  for( int i = nDigi -1; i >=0; i--){
    /// NULL for a dummy (OpenDigitizers), which also never opened an out file. Unlike the
    /// StopACQ loop above, this one does not skip dummies, so without this it segfaults on
    /// every run that had an unreachable IP.
    if( readDataThread[i] == NULL ) continue;
    if( readDataThread[i]->isRunning()){
      if( !chkSaveRun->isChecked() ) readDataThread[i]->Stop(); // if it is a save run, don't force stop the readDataThread, wait for it.
      /// A board whose link died mid-run never returns CAEN_FELib_Stop, so an unbounded wait()
      /// froze the GUI on "Collecting remaining data...". Give up after drainTimeoutSec, force Stop (the
      /// read loop checks it every ReadData return), and tell the operator the tail is lost.
      if( !readDataThread[i]->wait(drainTimeoutSec * 1000) ){
        /// BEFORE the forced join, not after: the join below is the thing that can hang, so a
        /// message printed after it is invisible for exactly as long as the operator needs it.
        /// LogMsgNow() ends in logInfo->repaint(), so this paints synchronously -- do NOT reach for
        /// processEvents() here, it would let the scalar tick re-enter UpdateScalar() and do
        /// blocking CAEN reads on a board whose read thread is being torn down.
        LogMsgNow("<font style=\"color: red;\"><b>Digi-" + QString::number(digi[i]->GetSerialNumber()) +
               " either not responsive or not drained after " + QString::number(drainTimeoutSec) + " sec. force stop, data tail is lost.</b></font>");
        readDataThread[i]->Stop();
        readDataThread[i]->wait();
        drainFailedSN.prepend(QString::number(digi[i]->GetSerialNumber()));
      }
    }
    if( chkSaveRun->isChecked() ) {
       digi[i]->CloseOutFile();
       LogMsg("Digi-" + QString::number(digi[i]->GetSerialNumber()) + " is done collecting all data.");
    }
  }

  /// A forced drain means the run's files are short by an unknown amount, so it must outlive
  /// this session's log panel. Built here because the loop above is the first place it is known,
  /// and only for a save run: a no-save run has no comment, no elog and no record to annotate.
  /// It is folded into stopComment because that is what carries text out of here -- the elog
  /// (<StopComment>, <RunComment> and the built-in fallback) and both RunTimeStamp files.
  if( chkSaveRun->isChecked() && !drainFailedSN.isEmpty() ){
    const bool many = drainFailedSN.size() > 1;
    drainWarning = "INCOMPLETE DATA: digi-" + drainFailedSN.join("/") + " did not drain within " + QString::number(drainTimeoutSec) + " s and "
                 + (many ? "were" : "was") + " force stopped; the tail of "
                 + (many ? "those files is" : "that file is") + " missing.";
    stopComment += " [" + drainWarning + "]";
    leRunComment->setText(stopComment);
  }

  // ============= the rest of the run record. Here, not at the "Run stopped" message above, so
  //               that <TotalFileSize>, <NumberOfFile>, <Bd:FileSize> and the drain outcome are
  //               final. CloseRunTimeStampRow() terminates the row WriteRunTimeStampDat() began.
  if( chkSaveRun->isChecked() ){
    CloseRunTimeStampRow(drainWarning);
    AppendElog(BuildElogMsg(ElogSection::StopRun), chromeWindowID);
    LogMsg("Run " + programPath + "/scripts/endRunScript.sh" );
    QProcess::startDetached(programPath + "/scripts/endRunScript.sh",
                            {expDataPath, rawDataPath, QString::number(runID)});
  }
  
  LogMsg("<b><font style=\"color : green;\">SOLARIS DAQ is ready for next run.</font></b>");

}

/// The run controls in the two states with the boards open: a run (chain) is live, or idle.
/// Close Digitizers is off while running: it frees digi[], and an auto-run timer would then
/// StartACQ() on freed boards. Opening/closing the digitizers sets the other buttons itself.
void MainWindow::SetRunControls(bool running){
  bnStartACQ->setEnabled(!running);
  bnStopACQ->setEnabled(running);
  bnComment->setEnabled(running && chkSaveRun->isChecked());
  bnOpenScope->setEnabled(!running);
  chkSaveRun->setEnabled(!running);
  cbDataFormat->setEnabled(!running);
  cbAutoRun->setEnabled(!running && chkSaveRun->isChecked());
  bnCloseDigitizers->setEnabled(!running);
  if( digiSetting ) digiSetting->EnableControl();
}

void MainWindow::AutoRun(){

  if( chkSaveRun->isChecked() == false){
    if( StartACQ() ) SetRunControls(true);
    return;
  }

  needManualComment = true;
  ///=========== always disconnect previous timer connection first
  disconnect(runTimer,  &QTimer::timeout, nullptr, nullptr);

  const int isRun = StartACQ();

  ///=========== timed runs: the timer stops the run (and, for repeated runs, starts the next)
  if( cbAutoRun->currentData().toInt() != 0 ){
    connect(runTimer, &QTimer::timeout, this, [=](){
      StopACQ();
      if( cbAutoRun->currentData().toInt() > 0 ) {
        SetRunControls(false);   // timed-run chain is done
      }else{
        LogMsg("Wait for 10 sec for next Run....");
        runTimer->stop();
        QTimer::singleShot(10000, this, [=](){
          if( ACQStopButtonPressed ) {
            ACQStopButtonPressed = false;
            return;
          }
          /// the only StartACQ() call that ignored its result: re-arming the timer after a
          /// failed start gives a StopACQ() for a run that never began.
          if( !StartACQ() ) return;
          runTimer->start(abs(cbAutoRun->currentData().toInt()) * 60 * 1000);
        });
      }
    });
  }

  if( isRun == 0 ) return;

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

  SetRunControls(true);   // also keeps Close Digitizers off while the chain is live

}

//*###################################################################### 
//*###################################################################### open and close digitizer
void MainWindow::OpenDigitizers(){

  LogMsgNow("<font style=\"color:blue;\">Opening " + QString::number(nDigi) + " Digitizers..... </font>");

  LogInfluxVersion();
  LogElogVersion();

  digi = new Digitizer2Gen*[nDigi];
  readDataThread = new ReadDataThread*[nDigi];

  nDigiConnected = 0;
  std::vector<SettingsRestore> pendingRestore;

  //Check path exist
  QDir dir(expDataPath + "/Settings/");
  if( !dir.exists() ) dir.mkpath(".");

  for( int i = 0; i < nDigi; i++){

    LogMsgNow("IP : " + IPList[i] + " | " + QString::number(i+1) + "/" + QString::number(nDigi));

    digi[i] = new Digitizer2Gen();
    digi[i]->OpenDigitizer(("dig2://" + IPList[i]).toStdString().c_str());

    if(digi[i]->IsConnected()){

      LogMsg("Opened digitizer : <font style=\"color:red;\">" + QString::number(digi[i]->GetSerialNumber()) + "</font>");

      readDataThread[i] = new ReadDataThread(digi[i], this);
      connect(readDataThread[i], &ReadDataThread::sendMsg, this, &MainWindow::LogMsg);

      //*------ setting_<SN>_<DPP>.dat: compare with what the board reported, write nothing yet.
      /// OpenDigitizer() has read every setting, so memory equals the board here. A file that
      /// differs is offered for restore once all boards are open (PromptSettingsRestore).
      QString settingFile = expDataPath + "/Settings/setting_" + QString::number(digi[i]->GetSerialNumber()) + "_" + QString::fromStdString(digi[i]->GetFPGAType().substr(4)) + ".dat";
      std::vector<Digitizer2Gen::SettingLine> lines;
      if( Digitizer2Gen::ReadSettingsFile(settingFile.toStdString().c_str(), lines) ){
        digi[i]->SetSettingFileName(settingFile.toStdString());
        std::vector<Digitizer2Gen::SettingDiff> diffs = digi[i]->DiffWithSettings(lines);
        if( diffs.empty() ){
          LogMsg("Setting file <b>" + settingFile + "</b> matches the board.");
        }else{
          LogMsg("Setting file <b>" + settingFile + "</b> differs from the board in " + QString::number(diffs.size()) + " setting(s).");
          pendingRestore.push_back({ i, settingFile, std::move(lines), std::move(diffs) });
        }
      }else{
        LogMsg("No setting file <b>" + settingFile + "</b>; the board keeps its settings.");
        digi[i]->SetSettingFileName("");
      }
      
      nDigiConnected ++;

      if( maxNumChannelAcrossDigitizer < digi[i]->GetNChannels()) maxNumChannelAcrossDigitizer = digi[i]->GetNChannels();

      int nCh = std::min((int) digi[i]->GetNChannels(), (int) MaxNumberOfChannel);
      oldAcceptedTimeNs[i] = 0;
      for( int ch = 0; ch < nCh; ch++) {
        oldTimeStamp[i][ch] = 0;
        oldSavedCount[i][ch] = 0;
        oldAcceptedCount[i][ch] = 0;
      }
    }else{
      /// FPGAType is only ever set once the board answered, so non-empty here means it
      /// connected but the firmware was refused (OpenDigitizer closed it, audit #12) —
      /// SetDummy() below overwrites it, hence reading it first.
      std::string fw = digi[i]->GetFPGAType();
      digi[i]->SetDummy(i);
      QString reason = fw.empty() ? "Cannot open digitizer."
                                  : "Firmware <b>" + QString::fromStdString(fw) + "</b> is not supported, digitizer closed.";
      LogMsg("<font style=\"color: red;\">" + reason + "</font> Use a dummy with serial number " + QString::number(i) + " and " + QString::number(digi[i]->GetNChannels()) + " ch.");

      readDataThread[i] = NULL;
    }
    QCoreApplication::processEvents(); // to prevent application busy.
  }

  /// Before the panels are built, so they show the settings the boards end up with.
  if( !pendingRestore.empty() ) PromptSettingsRestore(pendingRestore);

  if( nDigiConnected > 0 ){
    SetUpScalar();
    SetRunControls(false);
    if( nDigiConnected == 1 ) {
      bnSyncHelper->setEnabled(false);
    }else{
      bnSyncHelper->setEnabled(true);
    }
    bnOpenDigitizers->setEnabled(false);
    bnOpenDigitizers->setStyleSheet("");
    bnOpenScalar->setEnabled(true);

    singleHistograms = new SingleHistograms(digi, nDigi, rawDataPath, this);
    singleHistograms->SetInflux(influx, DatabaseName);   // may be null; the monitor self-disables
    bnSingleHistograms->setEnabled(true);

    analyzer = new Analyzer(digi, nDigi, this);
    if( influx ) analyzer->SetInflux(DatabaseIP, DatabaseToken, DatabaseName);   // may be null; the checkbox self-disables
    bnAnalyzer->setEnabled(true);

  }

  bnDigiSettings->setEnabled(true);
  bnCloseDigitizers->setEnabled(true);

  bnProgramSettings->setEnabled(false);
  bnNewExp->setEnabled(false);

  bnSOLSettings->setEnabled(CheckSOLARISpanelOK());

}

void MainWindow::PromptSettingsRestore(std::vector<SettingsRestore> & pending){

  QDialog dialog(this);
  dialog.setWindowTitle("Setting files differ from the boards");
  dialog.resize(900, 600);
  QVBoxLayout * layout = new QVBoxLayout(&dialog);

  QLabel * info = new QLabel("These boards report settings that differ from their saved setting files.\n"
                             "Restore: write only the settings that differ to the board, so the board ends up as in the file.\n"
                             "Update setting file: write the board's settings into the file (e.g. the settings were changed\n"
                             "but not saved before the program closed). The old file is kept as <file>.bak.\n"
                             "Keep: change neither.", &dialog);
  info->setTextFormat(Qt::PlainText);   // "<file>" is not a tag
  layout->addWidget(info);

  std::vector<QCheckBox *> restore;
  int nRows = 0;
  for( const SettingsRestore & r : pending ){
    QCheckBox * cb = new QCheckBox("Digi-" + QString::number(digi[r.digi]->GetSerialNumber()) + " : " + r.file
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
    const QString sn = "Digi-" + QString::number(digi[r.digi]->GetSerialNumber());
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

  if( choice == Update ){
    /// OpenDigitizer() read every setting and nothing has written since, so memory is the board:
    /// SaveSettingsToFile() writes exactly what the board has. The old file is kept as .bak.
    for( size_t k = 0; k < pending.size(); k++ ){
      const SettingsRestore & r = pending[k];
      const QString sn = QString::number(digi[r.digi]->GetSerialNumber());
      if( !restore[k]->isChecked() ){ LogMsg("Digi-" + sn + ": setting file left as it is."); continue; }
      const QString bak = r.file + ".bak";
      QFile::remove(bak);
      const bool backedUp = QFile::copy(r.file, bak);
      QFile(r.file).setPermissions(QFile(r.file).permissions() | QFileDevice::WriteOwner);   // a read-only file cannot be updated
      const int flag = digi[r.digi]->SaveSettingsToFile(r.file.toStdString().c_str());
      std::vector<Digitizer2Gen::SettingLine> now;
      const bool matches = flag == 1 && Digitizer2Gen::ReadSettingsFile(r.file.toStdString().c_str(), now)
                           && digi[r.digi]->DiffWithSettings(now).empty();
      if( matches ){
        LogMsg("Digi-" + sn + ": setting file <b>" + r.file + "</b> updated from the board"
               + (backedUp ? " (old file kept as " + bak + ")." : "."));
      }else{
        LogMsg("<font style=\"color: red;\">Digi-" + sn + ": could not update <b>" + r.file + "</b>"
               + (backedUp ? " (the old file is in " + bak + ")" : "") + ".</font>");
      }
    }
    return;
  }

  for( size_t k = 0; k < pending.size(); k++ ){
    const SettingsRestore & r = pending[k];
    const QString sn = QString::number(digi[r.digi]->GetSerialNumber());
    if( !restore[k]->isChecked() ){ LogMsg("Digi-" + sn + ": kept the board's settings."); continue; }
    LogMsgNow("Digi-" + sn + ": restoring " + QString::number(r.diffs.size()) + " setting(s) from <b>" + r.file + "</b> ...");
    int nWritten = 0;
    int nFail = 0;
    { /// ApplySettings re-reads memory, so the group lists what the restore changed (old -> new)
      Digitizer2Gen::ChangeGroup group(digi[r.digi], "Restore settings from " + QFileInfo(r.file).fileName().toStdString());
      nFail = digi[r.digi]->ApplySettings(r.lines, &nWritten);
    }
    if( nFail == 0 ){
      LogMsg("Digi-" + sn + ": restored, " + QString::number(nWritten) + " setting(s) written.");
    }else{
      LogMsg("<font style=\"color: red;\">Digi-" + sn + ": " + QString::number(nFail) + " of " + QString::number(nWritten)
             + " setting(s) refused by the board (see console).</font>");
    }
  }
}

void MainWindow::CloseDigitizers(){

  if( digi == NULL) return;

  if( scope ){
    scope->close();
    delete scope;
    scope = NULL;
  }

  if(scalar && nDigiConnected > 0 ){ // scalar is child of this, This MUST after scope, because scope tell scalar to update ACQ status
    scalar->close();
    if( scalarThread->isRunning()){
      scalarThread->Stop();
      scalarThread->wait();
    }
    CleanUpScalar(); // this use digi->GetNChannels(); 
  }

  if( singleHistograms ){
    singleHistograms->close();
    delete singleHistograms;
    singleHistograms = NULL;
  }
  /// Before digi[] goes: the Analyzer's builder holds pointers into each board's hitRing, and its
  /// destructor joins both worker threads.
  if( analyzer ){
    analyzer->close();
    delete analyzer;
    analyzer = NULL;
  }
  
  if( digiSetting ){
    digiSetting->close();
    delete digiSetting;
    digiSetting = NULL;
  }

  if( solarisSetting ){
    solarisSetting->close();
    delete solarisSetting;
    solarisSetting = NULL;
  }

  for( int i = 0; i < nDigi; i++){
    if( digi[i] == NULL) continue;

    /// The read thread is joined FIRST, before anything touches digi[i]. ReadDataThread::run()
    /// loops on digi->ReadData(), so closing or deleting the digitizer underneath it is a
    /// use-after-free. AutoRun() now disables bnCloseDigitizers for the life of a run chain, so
    /// this should no longer be reachable mid-run -- but ~MainWindow() also comes through here,
    /// and the join is what makes that safe. Stop() makes run() leave at its next pass, and
    /// ReadData()'s own 100 ms endpoint timeout bounds how long that takes.
    if( readDataThread[i] != NULL ){
      LogMsg("Waiting for readData Thread .....");
      readDataThread[i]->Stop();
      readDataThread[i]->wait();
      delete readDataThread[i];
      readDataThread[i] = NULL;
    }

    /// Only now is it safe to flush the run file. Closing mid-run used to leave it open, so the
    /// tail sitting in the stdio buffer was lost and the file never got its read-only bit.
    /// CloseOutFile() is a no-op when no file is open and is safe to call twice.
    digi[i]->CloseOutFile();

    if( digi[i]->IsConnected() ){
      int digiSN = digi[i]->GetSerialNumber();
      LogMsg("Save digi-"+ QString::number(digiSN) + " Settings to " + programPath + "/tempSettings/");
      digi[i]->SaveSettingsToFile((programPath + "/tempSettings/Setting_" + QString::number(digiSN)).toStdString().c_str());
    }
    int closedSN = digi[i]->GetSerialNumber();
    digi[i]->CloseDigitizer();
    delete digi[i];
    digi[i] = NULL;

    LogMsg("Closed Digitizer : " + QString::number(closedSN));
  }
  delete [] digi;
  delete [] readDataThread;
  digi = NULL;
  readDataThread = NULL;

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

  LogMsg("Closed all digitizers and readData Threads.");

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

  /// Writes the settings to one board and logs one line for it, with OK or what failed.
  /// Writes the settings to one board; the change log reports, per board, what changed and what failed.
  auto WriteSync = [&](unsigned int i, const std::vector<std::pair<Reg, std::string>> & settings){
    Digitizer2Gen::ChangeGroup group(digi[i], "Sync Helper");
    for( const auto & [para, value] : settings ) digi[i]->WriteValue(para, value);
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
    LogMsg("Sync Helper : <b>Software CLK-OUT --> CLK-IN</b> (master = Digi-" + QString::number(digi[0]->GetSerialNumber()) + ")");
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
  if( digi ){
    if( !scope ){
      scope = new Scope(digi, nDigi, readDataThread);
      connect(scope, &Scope::CloseWindow, this, [=](){ bnStartACQ->setEnabled(true); });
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

    }else{
      scope->show();
      scope->activateWindow();
      if( digiSetting ) digiSetting->EnableControl();
    }
  }

  bnStartACQ->setEnabled(false);
}

//^###################################################################### Open digitizer setting panel
void MainWindow::OpenDigitizersSettings(){
  LogMsg("Open digitizers Settings Panel");

  if( digiSetting == NULL){
    digiSetting = new DigiSettingsPanel(digi, nDigi, expDataPath + "/Settings/");
    connect(digiSetting, &DigiSettingsPanel::SendLogMsg, this, &MainWindow::LogMsg);
    connect(digiSetting, &DigiSettingsPanel::UpdateOtherPanels, this, [=](){ UpdateAllPanel(1);});

  }else{
    digiSetting->show();
    digiSetting->activateWindow();
  }
  digiSetting->UpdatePanelFromMemory();
}

//^###################################################################### Open SOLARIS setting panel
void MainWindow::OpenSOLARISpanel(){
  LogMsg("Open SOLARIS Panel.");
  solarisSetting->show();
  solarisSetting->UpdatePanelFromMemory();
  solarisSetting->activateWindow();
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

  /// All four //C tag lines carry the same thing -- a brace-delimited, comma-separated list --
  /// and each used to extract it with its own copy of this, building a fresh QRegularExpression
  /// every time. The regex is now built once for the whole program; it never varies.
  static const QRegularExpression quoteOrBackslash("[\"\\\\]");
  auto ParseBraceList = [this](const QString & line, QStringList & out) -> bool {
    int in1 = line.indexOf("{");
    int in2 = line.lastIndexOf("}");
    if( in2 <= in1 ){
      LogMsg("Problem Found for the Mapping.h.");
      return false;
    }
    out = line.mid(in1 + 1, in2 - in1 - 1).trimmed().remove(quoteOrBackslash).split(",");
    return true;
  };

  bool startRecord = false;
  QTextStream in(&file);
  while (!in.atEnd()) {
    QString line = in.readLine();

    if( line.contains("//^")) continue;
    if( line.contains("// //")) continue;
    if( line.contains("////")) continue;

    if( line.contains("//C=")){ // detType
      if( !ParseBraceList(line, detType) ) return false;
    }
    if( line.contains("//C%")){ // groupName
      if( !ParseBraceList(line, detGroupName) ) return false;
    }
    if( line.contains("//C&")){ //groupID
      QStringList haha;
      if( !ParseBraceList(line, haha) ) return false;
      for( int i = 0; i < haha.size(); i++) {
        int groupID = haha[i].toInt();
        /// Every group ID reaches SOLARISpanel as an index into chkAll[MaxDetGroup],
        /// groupBox[MaxDetGroup][..][..] and cbTrigger[MaxDetGroup][..]. Nothing downstream
        /// clamps it, so an out-of-range value here writes through a widget array.
        if( groupID < 0 || groupID >= MaxDetGroup ){
          LogMsg("Mapping.h : detector group ID " + QString::number(groupID) + " is out of range [0, " + QString::number(MaxDetGroup) + ").");
          return false;
        }
        detGroupID.push_back(groupID);
      }
    }
    if( line.contains("//C#")){ //detMaxID
      QStringList haha;
      if( !ParseBraceList(line, haha) ) return false;
      for( int i = 0; i < haha.size(); i++) detMaxID.push_back(haha[i].toInt());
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
               +  QString::number(digi[i]->GetSerialNumber()) + " : " 
                + QString::number(digi[i]->GetNChannels()) + " Ch.");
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
  solarisSetting = new SOLARISpanel(digi, nDigi, analysisPath, mapping, detType, detGroupName, detGroupID, detMaxID);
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
/// Digitizer2Gen::EnsureStatEvents() plus the log line. With EnStatEvents off the scalar's Trg/Saved
/// columns would silently read 0.
void MainWindow::EnsureStatEvents(int i){
  const QString msg = StatEventsMessage(digi[i]->EnsureStatEvents());
  if( !msg.isEmpty() ) LogMsg("digi-" + QString::number(digi[i]->GetSerialNumber()) + " : " + msg);
}

void MainWindow::OpenScaler(){
  for( int i = 0; i < (int) nDigi; i++ ) EnsureStatEvents(i);
  scalar->show();
  if( isACQRunning ) {
    lbScalarACQStatus->setText("<font style=\"color: green;\"><b>ACQ On</b></font>");
  }else{
    lbScalarACQStatus->setText("<font style=\"color: red;\"><b>ACQ Off</b></font>");
  }

  scalarThread->start();

  RepositionScalar();

  scalar->activateWindow();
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
  scalarLayout->addWidget(lbLastUpdateTime, 0, 1, 1, nDigi);

  lbScalarACQStatus = new QLabel("ACQ status", scalar);
  lbScalarACQStatus->setAlignment(Qt::AlignCenter);
  scalarLayout->addWidget(lbScalarACQStatus, 1, 1, 1, nDigi);

  /// One container widget per column -- the channel numbers, then one per board -- instead of
  /// every label and line edit directly in scalarLayout. Qt paints sibling widgets with one
  /// recursion level per sibling (QWidgetPrivate::paintSiblingsRecursive), and at 128 line edits
  /// per board, 16 boards under one parent overflowed the default 8 MB stack and segfaulted on the
  /// first paint (tests/scalarTiming --paint-only). Per box it is ~130 siblings at most.
  /// Containers are added AlignTop so a board with fewer channels keeps its natural height instead
  /// of being stretched, which would pull its rows out of line with the channel numbers.
  auto makeBox = [this](int col){
    QWidget * box = new QWidget(scalar);
    QGridLayout * grid = new QGridLayout(box);
    grid->setSpacing(0);
    grid->setContentsMargins(0, 0, 0, 0);
    scalarLayout->addWidget(box, 2, col, Qt::AlignTop);
    scalarBoxes.push_back(box);
    return grid;
  };

  /// Box rows: 0 board name, 1 file size, 2 column headers, 3.. one per channel.
  /// The channel-number labels are fixed to a line edit's height, so row ch of this box lines up
  /// with row ch of every board box.
  const int rowH = QLineEdit().sizeHint().height();

  ///==== the channel-number column
  {
    QGridLayout * grid = makeBox(0);
    grid->addWidget(new QLabel(" ", scalarBoxes.back()), 0, 0);   // spacers, as tall as the
    grid->addWidget(new QLabel(" ", scalarBoxes.back()), 1, 0);   // board-name / file-size rows
    grid->addWidget(new QLabel("Ch", scalarBoxes.back()), 2, 0);
    for( int ch = 0; ch < maxNumChannelAcrossDigitizer; ch++){
      QLabel * lbCH = new QLabel(QString::number(ch), scalarBoxes.back());
      lbCH->setAlignment(Qt::AlignCenter);
      lbCH->setFixedHeight(rowH);
      grid->addWidget(lbCH, 3 + ch, 0);
    }
  }

  ///===== create the trigger and accept
  leTriggers.assign(nDigi, {});
  leAccepted.assign(nDigi, {});
  lbFileSize.assign(nDigi, nullptr);
  for( int iDigi = 0; iDigi < nDigi; iDigi++){
    QGridLayout * grid = makeBox(1 + iDigi);
    QWidget * box = scalarBoxes.back();

    QLabel * lbDigi = new QLabel("Digi-" + QString::number(digi[iDigi]->GetSerialNumber()), box);
    lbDigi->setAlignment(Qt::AlignCenter);
    grid->addWidget(lbDigi, 0, 0, 1, 2);

    lbFileSize[iDigi] = new QLabel("file Size", box);
    lbFileSize[iDigi]->setAlignment(Qt::AlignCenter);
    grid->addWidget(lbFileSize[iDigi], 1, 0, 1, 2);

    /// Column names state WHAT is counted, not just "Trig.": the first is the DPP's raw
    /// trigger rate (SelfTrgRate), the second is the ACCEPTED rate -- hits ReadData() actually
    /// delivered, per second of host time. Not the board's savedEventCount: that counts before
    /// the hardware coincidence (a TRGIN-gated channel read 15 Hz saved for 5 Hz of data).
    QLabel * lbA = new QLabel("Triggers [Hz]", box);
    lbA->setAlignment(Qt::AlignCenter);
    grid->addWidget(lbA, 2, 0);
    QLabel * lbB = new QLabel("Accepted [Hz]", box);
    lbB->setAlignment(Qt::AlignCenter);
    grid->addWidget(lbB, 2, 1);

    /// Clamped the same way UpdateScalar() clamps its own loops. A board reporting more
    /// channels than MaxNumberOfChannel would otherwise build rows that nothing ever fills.
    const int nCh = std::min<int>(digi[iDigi]->GetNChannels(), MaxNumberOfChannel);
    leTriggers[iDigi].assign(nCh, nullptr);
    leAccepted[iDigi].assign(nCh, nullptr);
    for( int ch = 0; ch < nCh; ch++){
      leTriggers[iDigi][ch] = new QLineEdit(box);
      leTriggers[iDigi][ch]->setReadOnly(true);
      leTriggers[iDigi][ch]->setAlignment(Qt::AlignRight);
      grid->addWidget(leTriggers[iDigi][ch], 3 + ch, 0);

      leAccepted[iDigi][ch] = new QLineEdit(box);
      leAccepted[iDigi][ch]->setReadOnly(true);
      leAccepted[iDigi][ch]->setAlignment(Qt::AlignRight);
      leAccepted[iDigi][ch]->setStyleSheet("background-color: #F0F0F0;");
      grid->addWidget(leAccepted[iDigi][ch], 3 + ch, 1);
    }
  }

}


void MainWindow::CleanUpScalar(){

  if( scalarBoxes.empty() ) return;

  /// Each box owns its column's labels and line edits, so deleting the boxes frees every widget
  /// the three vectors point at -- the vectors are only cleared, never deleted through.
  for( size_t i = 0; i < scalarBoxes.size(); i++) delete scalarBoxes[i];
  scalarBoxes.clear();
  lbFileSize.clear();
  leTriggers.clear();
  leAccepted.clear();

  /// The two labels SetUpScalar() puts outside the boxes.
  delete lbLastUpdateTime;  lbLastUpdateTime  = nullptr;
  delete lbScalarACQStatus; lbScalarACQStatus = nullptr;

}

void MainWindow::UpdateScalar(){
  if( !digi ) return;
  if( scalar->isVisible() == false ) return;   // scalar: made in the constructor, never deleted

  lbLastUpdateTime->setText("Last update: " + QDateTime::currentDateTime().toString("MM.dd hh:mm:ss"));

  if( influx && scalarOutputInflux) influx->ClearDataPointsBuffer();
  std::string haha[MaxNumberOfChannel];
  double acceptedRate[MaxNumberOfChannel];

  ///===== Get trigger for all channel
  unsigned long totalFileSize  = 0;
  for( int iDigi = 0; iDigi < nDigi; iDigi ++ ){
    if( digi[iDigi]->IsDummy() ) continue;

    /// The scalar panel is built once per digitizer list. If the list has grown since, these are
    /// shorter than nDigi and there is no row to write into.
    if( iDigi >= (int) leTriggers.size() ) break;

    /// One bound for both loops below. haha[] and acceptedRate[] are std::string[64]/double[64] and
    /// the InfluxDB loop used to run to GetNChannels() unclamped, so a board reporting more than
    /// 64 channels read a non-trivial object out of bounds. The widget row's own length is in the
    /// min too, so a board that reports a different channel count than it did when the panel was
    /// built cannot walk off the end of it.
    const int nCh = std::min<int>({ (int) digi[iDigi]->GetNChannels(),
                                    (int) MaxNumberOfChannel,
                                    (int) leTriggers[iDigi].size() });

    /// Reset per board. These live outside the iDigi loop, so a channel whose read failed used to
    /// report the *previous* board's value rather than nothing.
    for( int ch = 0; ch < MaxNumberOfChannel; ch ++){ haha[ch] = "0"; acceptedRate[ch] = 0; }

    /// One statistics read per board instead of three blocking round-trips per channel. ReadStat()
    /// fills realTime/savedEventCount for every channel in a single CAEN_FELib_ReadData and
    /// refreshes the SelfTrgRate cache; at 4 boards x 64 channels this was 768 synchronous
    /// round-trips every 2 s, on the GUI thread.
    ///
    /// By design this also runs when no board is acquiring: the scalar shows the live trigger
    /// rates whenever it is open, not only during a run. Do not skip boards with !IsAcqOn().
    digi[iDigi]->ReadStat();

    /// Accepted rate time base: host clock, once per board. The hits are counted as they reach
    /// the host, so the board's realTime (the stats snapshot's clock) is the wrong reference.
    /// No rate on the first tick after start/open (baseline only) or below 1 s (a tick that
    /// was delayed and then caught up).
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t dtNs  = nowNs - oldAcceptedTimeNs[iDigi];
    const bool haveRate = oldAcceptedTimeNs[iDigi] > 0 && dtNs > 1e9;
    oldAcceptedTimeNs[iDigi] = nowNs;

    for( int ch = 0; ch < nCh; ch ++){
      haha[ch] = digi[iDigi]->GetSettingValueFromMemory(PHA::CH::SelfTrgRate, ch);

      unsigned long kaka = digi[iDigi]->GetSavedEventCount(ch);
      unsigned long time = digi[iDigi]->GetRealTime(ch);
      ///* it seems that the ChannelRealtime is not in ns for VX2730.
      /// Carried over from the per-parameter read this replaced and NOT re-verified against the
      /// statistics endpoint -- the test station is a VX2745, which needs no divisor. Check the
      /// rates on a VX2730 before trusting them.
      if( digi[iDigi]->GetModelName() == "VX2730" ){ time = time / 4;}

      leTriggers[iDigi][ch]->setText(QString::fromStdString(haha[ch]));

      /// The board counters are no longer displayed; the elog's <SavedCount>/<Realtime> read them.
      oldSavedCount[iDigi][ch] = kaka;
      oldTimeStamp[iDigi][ch] = time;

      const uint64_t acc = digi[iDigi]->GetAcceptedCount(ch);
      if( haveRate && acc >= oldAcceptedCount[iDigi][ch] ){
        acceptedRate[ch] = (acc - oldAcceptedCount[iDigi][ch]) * 1e9 / dtNs;
      }else{
        acceptedRate[ch] = 0;
      }
      oldAcceptedCount[iDigi][ch] = acc;

      /// keep the rates, the elog template reads them at stop-run without touching the hardware
      lastSelfTrgRate[iDigi][ch] = atof(haha[ch].c_str());
      lastAcceptedRate[iDigi][ch] = acceptedRate[ch];

      leAccepted[iDigi][ch]->setText(QString::number(acceptedRate[ch],'f', 1));

    }

    /// Board-level label, so once per board -- it was inside the channel loop, rebuilding the
    /// same string 64 times a tick.
    lbFileSize[iDigi]->setText(QString::number(digi[iDigi]->GetTotalFilesSize()/1024./1024.) + " MB");

    ///============== push the trigger, acceptedRate rate database
    if( influx && scalarOutputInflux ){
      for( int ch = 0; ch < nCh; ch++ ){
        influx->AddDataPoint("Rate,Bd=" + std::to_string(digi[iDigi]->GetSerialNumber()) + ",Ch=" + QString::number(ch).rightJustified(2, '0').toStdString() + " value=" + haha[ch]);
        if( !std::isnan(acceptedRate[ch]) )  influx->AddDataPoint("AccpRate,Bd=" + std::to_string(digi[iDigi]->GetSerialNumber()) + ",Ch=" + QString::number(ch).rightJustified(2, '0').toStdString() + " value=" + std::to_string(acceptedRate[ch]));
      }
    }
    totalFileSize +=  digi[iDigi]->GetTotalFilesSize();
  }

  if( influx && influx->GetDataLength() > 0 && scalarOutputInflux ){
    if( chkSaveRun->isChecked() ) influx->AddDataPoint("FileSize value=" + std::to_string(totalFileSize));
    influx->WriteData(DatabaseName.toStdString());
    influx->ClearDataPointsBuffer();
  }

  //TODO record ADC temperature, and status. In this case, the digiSetting is only UpdateFromMemory, manually looping digitizers and get the status.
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
  QCheckBox * chkSaveSubFolder = new QCheckBox("Save runs in sub-folders", &dialog);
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
    isSaveSubFolder = chkSaveSubFolder->isChecked();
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

    UpdateDataPaths();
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
      }

      count ++;
      line = in.readLine();
    }

    if( ElogPort.isEmpty() ) ElogPort = defaultElogPort;
    if( count <= 12 ) ElogUseSSL = (ElogPort == "443"); // setting file older than the SSL option, derive it from the port

    if( count >= 3 ) {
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
      logMsgHTMLMode = true;

      UpdateDataPaths();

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
    }else{
      QFileInfo dirInfo(dir.absolutePath());
      if( !dirInfo.isWritable() ){
        LogMsg("<font style=\"color : red;\">Raw data path " +  rawDataPath + " is not writable.</font>");
        bnProgramSettings->setStyleSheet("color: red;");
        bnOpenDigitizers->setEnabled(false);
        bnNewExp->setEnabled(false);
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
    }else{
      LogMsg("<font style=\"color : red;\">Digitizer IP list is empty.</font>");
      bnProgramSettings->setStyleSheet("color: red;");
      bnOpenDigitizers->setEnabled(false);
      return false;
    }

    if(analysisPath.isEmpty()) {
      LogMsg("Analysis Path is empty.");
      bnNewExp->setEnabled(false);
    }

    return true;

  }else{

    bnProgramSettings->setStyleSheet("color: red;");
    bnNewExp->setEnabled(false);
    bnOpenDigitizers->setEnabled(false);
    return false;
  }
}

/// expDataPath, rawDataPath and rootDataPath from masterExpDataPath and expName (the branch name,
/// never a "remotes/origin/X" ref). On the SOLARIS DAQ PC the raw data sit directly in the
/// experiment folder and the root files on /mnt/data1.
void MainWindow::UpdateDataPaths(){
  expDataPath  = masterExpDataPath + "/" + expName;
  OpenLogFile();
  rawDataPath  = expDataPath + "/data_raw/";
  rootDataPath = expDataPath + "/root_data/";

  if( qEnvironmentVariable("PCName") == "solaris-daq" ){
    LogMsg("This is SOLARIS DAQ....");
    rawDataPath = expDataPath + "/";
    LogMsg("Raw Data Path : " + rawDataPath);
    rootDataPath = "/mnt/data1/" + expName + "/";
    LogMsg("Root Data Path : " + rootDataPath);
  }
}

void MainWindow::SaveProgramSettings(){

  if( masterExpDataPath.isEmpty() ){
    LogMsg("<font style=\"color : red;\">Exp Data Path is empty.</font>");
    return;
  }

  QFile file(programPath + "/programSettings.txt");
  
  if( !file.open(QIODevice::Text | QIODevice::WriteOnly) ){
    LogMsg("<font style=\"color : red;\">Cannot write " + programPath + "/programSettings.txt</font>");
    return;
  }

  file.write((masterExpDataPath+"\n").toStdString().c_str());
  file.write( isSaveSubFolder ? "SubFolder\n" : "SingleFolder\n" );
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
  file.write("//------------end of file.");
  
  file.close();
  LogMsg("Saved program settings to <b>"+programPath + "/programSettings.txt</b>.");

}

void MainWindow::OpenDirectory(int id){ 
  QFileDialog fileDialog(this);
  fileDialog.setFileMode(QFileDialog::Directory);
  fileDialog.exec();

  switch (id){
    case 1 : lAnalysisPath->setText(fileDialog.selectedFiles().at(0)); break;
    case 2 : lExpDataPath->setText(fileDialog.selectedFiles().at(0)); break;
  }
}

void MainWindow::DecodeIPList(){
  //------- decode IPListStr
  nDigi = 0;
  IPList.clear();
  /// Strip into a local. IPListStr is what gets written back to programSettings.txt, so mutating
  /// it here would persist the stripped form as the user's setting.
  QStringList parts = QString(IPListStr).replace(' ', "").split(".");
  /// The string is free-form -- a QLineEdit, or line 4 of programSettings.txt -- and the callers
  /// only check it is non-empty, so "192.168.1" would index past the end.
  if( parts.size() < 4 ){
    LogMsg("<font style=\"color:red;\">Digitizer IP list \"" + IPListStr + "\" is not of the form xxx.xxx.xxx.n[,n][-n]. No digitizer configured.</font>");
    return;
  }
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
    runID = -1;
    elog->SetID(0);

    WriteExpNameSh();
    
  }

  QTextStream in(&file);
  QString line = in.readLine();

  int count = 0;
  while( !line.isNull()){

    int index = line.indexOf("=");
    QString haha = line.mid(index+1).remove(" ").remove("\"");

    switch (count){
      case 0 : expName = haha; break;
      case 1 : runID = haha.toInt(); break;
      case 2 : elog->SetID(haha.toInt()); break;
    }

    count ++;
    line = in.readLine();
  }

  leExpName->setText(expName);
  leRunID->setText(QString::number(runID));

  return true;

}

void MainWindow::WriteExpNameSh(){

  QDir dir(rawDataPath);
  if( !dir.exists() ) dir.mkpath(".");

  //----- create the expName.sh
  QFile file2(rawDataPath + "/expName.sh");
  
  if( !file2.open(QIODevice::Text | QIODevice::WriteOnly) ){
    LogMsg("<font style=\"color : red;\">Cannot write " + rawDataPath + "/expName.sh</font>");
    return;
  }
  file2.write(("expName="+ expName + "\n").toStdString().c_str());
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

  UpdateDataPaths();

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
  logMsgHTMLMode = true;
  LogMsg("<font style=\"color red;\"> !!!! Please Create a new Elog with name <b>" + GetElogName() + "</b>. </font>");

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

  UpdateDataPaths();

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
  /// Same as OpenSingleHistograms: the button is only enabled once OpenDigitizers() has made
  /// one, so a null pointer would mean digi[] is not ready.
  if( analyzer == nullptr ) return;
  analyzer->show();
  analyzer->activateWindow();
}

void MainWindow::OpenSingleHistograms(){
  /// The button is only enabled once OpenDigitizers() has made the window (and is disabled when
  /// it is deleted), so a null pointer would mean digi[] is not ready.
  if( singleHistograms == nullptr ) return;
  singleHistograms->show();
  singleHistograms->activateWindow();
  singleHistograms->LoadSetting();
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

    if( logFile ){
      /// the file gets the text as shown on screen, without the HTML tags
      const QString line = logMsgHTMLMode ? QTextDocumentFragment::fromHtml(outputStr).toPlainText() : outputStr;
      logFile->write((line + "\n").toUtf8());
      logFile->flush();
    }
}

/// Opens expDataPath/Logs/Log_<time>.dat for appending. Does nothing if that experiment's file is
/// already open. The first file of the session also gets everything logged before it opened
/// (program settings, etc.); when the experiment changes, the old file is closed with a note.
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
    file->write((logInfo->toPlainText() + "\n").toUtf8());
  }else{
    file->write(QString("[%1] Log continued from the previous experiment.\n")
                .arg(QDateTime::currentDateTime().toString("MM.dd hh:mm:ss")).toUtf8());
  }
  file->flush();
  logFile = file;

  LogMsg("Log file : <b>" + logFile->fileName() + "</b>");
}

void MainWindow::LogToFileOnly(const QString & plainText){
  if( !logFile ) return;
  logFile->write(QString("[%1] %2\n").arg(QDateTime::currentDateTime().toString("MM.dd hh:mm:ss"), plainText).toUtf8());
  logFile->flush();
}

void MainWindow::LogSettingChanges(unsigned int serialNumber, const QString & title, const std::vector<SettingChange> & changes){
  if( changes.empty() ) return;

  const QString digiStr = "Digi-" + QString::number(serialNumber);

  /// "Digi-12345 | ChThreshold, CH:5 : 200 -> 300 |OK."
  auto Line = [&](const SettingChange & c, bool html){
    auto V = [&](const std::string & s){
      const QString q = s.empty() ? "(none)" : QString::fromStdString(s);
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
  for( const SettingChange & c : changes ) if( !c.ok ) nFail ++;
  const int nOK = (int) changes.size() - nFail;

  QString head = digiStr + " | " + title.toHtmlEscaped() + " : " + QString::number(nOK) + " setting(s) changed";
  if( nFail > 0 ) head += ", <font style=\"color : red;\">" + QString::number(nFail) + " failed</font>";

  /// a short list goes on screen; a long one (a settings file, program defaults) only to the file
  const bool listOnScreen = ( changes.size() <= 10 || !logFile );
  if( !listOnScreen ) head += " (the list is in the log file)";
  LogMsg(head);

  for( const SettingChange & c : changes ){
    if( listOnScreen || !c.ok ){
      LogMsg(Line(c, true));
    }else{
      LogToFileOnly("    " + Line(c, false));
    }
  }
}

void MainWindow::CloseLogFile(){
  if( !logFile ) return;
  printf("-------- close log file %s\n", logFile->fileName().toStdString().c_str());
  logFile->close();
  delete logFile;
  logFile = nullptr;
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

  /// Every exit of this function must run it: the old code returned early without telling the
  /// windows, which then kept a pointer to the just-deleted singleton. The windows' contracts
  /// are "null/unset = disable the output UI", so they must hear about failures too.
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

  // hand the (possibly null) singleton to any live window; the Rate Monitor's Influx out
  // enables itself only when a healthy connection came through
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
      if( digi[i]->IsDummy() ) continue;
      msg += "FileSize ("+ QString::number(digi[i]->GetSerialNumber()) +"): "
           + QString::number(digi[i]->GetTotalFilesSize()/1024./1024.) + " MB <br />";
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
    if( digi[i]->IsDummy() ) continue;
    totalFileSize     += digi[i]->GetTotalFilesSize();
    totalNumberOfFile += digi[i]->GetOutFileIndex() + 1;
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
  elogTemplate->boardValid = [this](int bd){ return digi && bd >= 0 && bd < nDigi && !digi[bd]->IsDummy(); };
  elogTemplate->nChannel   = [this](int bd){
    if( !digi || bd < 0 || bd >= nDigi ) return 0;
    return std::min((int) digi[bd]->GetNChannels(), (int) MaxNumberOfChannel);
  };

  //-------- <Bd:Prop>
  elogTemplate->boardVar = [this](int bd, const QString & prop, bool & ok) -> QString {
    ok = true;
    if( !digi || bd < 0 || bd >= nDigi ){ ok = false; return QString(); }
    Digitizer2Gen * d = digi[bd];

    if( prop.compare("SN"          , Qt::CaseInsensitive) == 0 ||
        prop.compare("SerialNumber", Qt::CaseInsensitive) == 0 ) return QString::number(d->GetSerialNumber());
    if( prop.compare("Model"       , Qt::CaseInsensitive) == 0 ) return QString::fromStdString(d->GetModelName());
    if( prop.compare("FPGAType"    , Qt::CaseInsensitive) == 0 ) return QString::fromStdString(d->GetFPGAType());
    if( prop.compare("FPGAVer"     , Qt::CaseInsensitive) == 0 ) return QString::number(d->GetFPGAVersion());
    if( prop.compare("NChannel"    , Qt::CaseInsensitive) == 0 ) return QString::number(d->GetNChannels());
    if( prop.compare("FileSize"    , Qt::CaseInsensitive) == 0 ) return FormatFileSize(d->GetTotalFilesSize());
    if( prop.compare("FileSizeMB"  , Qt::CaseInsensitive) == 0 ) return QString::number(d->GetTotalFilesSize()/1024./1024.);
    if( prop.compare("FileSizeByte", Qt::CaseInsensitive) == 0 ) return QString::number(d->GetTotalFilesSize());
    if( prop.compare("NumberOfFile", Qt::CaseInsensitive) == 0 ) return QString::number(d->GetOutFileIndex() + 1);
    if( prop.compare("FileName"    , Qt::CaseInsensitive) == 0 ) return QString::fromStdString(d->GetOutFileName());

    /// any board parameter, from the settings cache, e.g. <Bd:TestPulsePeriod>
    bool found = false;
    const QString value = QString::fromStdString(d->GetBoardSettingByName(prop.toStdString(), &found));
    ok = found;
    return value;
  };

  //-------- <Bd:Ch:Prop>
  elogTemplate->chVar = [this](int bd, int ch, const QString & prop, bool & ok) -> QString {
    ok = true;
    if( !digi || bd < 0 || bd >= nDigi || ch < 0 || ch >= MaxNumberOfChannel ){ ok = false; return QString(); }
    Digitizer2Gen * d = digi[bd];

    if( prop.compare("TrigRate"   , Qt::CaseInsensitive) == 0 ||
        prop.compare("SelfTrgRate", Qt::CaseInsensitive) == 0 ) return QString::number(lastSelfTrgRate[bd][ch], 'f', 1);
    if( prop.compare("AcceptRate" , Qt::CaseInsensitive) == 0 ) return QString::number(lastAcceptedRate[bd][ch], 'f', 1);
    if( prop.compare("SavedCount" , Qt::CaseInsensitive) == 0 ) return QString::number(oldSavedCount[bd][ch]);
    if( prop.compare("Realtime"   , Qt::CaseInsensitive) == 0 ) return QString::number(oldTimeStamp[bd][ch]/1e9, 'f', 3);

    /// any channel parameter, from the settings cache, e.g. <Bd:Ch:TriggerThreshold>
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

/// Writes the run's row, in two calls for a stop: this one, then CloseRunTimeStampRow() once
/// the drain outcome is known. The stop half deliberately leaves the row unterminated, so a
/// crash during the drain cannot lose it -- see CloseRunTimeStampRow().
void MainWindow::WriteRunTimeStampDat(bool isStartRun, QString timeStr){

  /// Terminates whatever the previous run left dangling, or the next row is glued onto the
  /// dead one: the csv start half has never had a newline, and the stop half does not get one
  /// until CloseRunTimeStampRow(). Only before a row that starts a run. Its own open, so the
  /// writes below can stay O_APPEND -- the kernel keeps them at the end, where a seek to a
  /// size() that NFS has cached would not.
  auto terminateDanglingRow = [](const QString & path){
    QFile f(path);
    if( f.size() == 0 || !f.open(QIODevice::ReadWrite) ) return;
    f.seek(f.size() - 1);
    if( f.read(1) != "\n" ){
      f.seek(f.size());
      f.write("\n");
    }
    f.close();
  };

  const QString datPath = RunTimeStampPath("dat");
  const QString csvPath = RunTimeStampPath("csv");
  if( isStartRun ){
    terminateDanglingRow(datPath);
    terminateDanglingRow(csvPath);
  }

  QFile file(datPath);

  if( file.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){

    if( isStartRun ){
      file.write(("Start Run | " + QString::number(runID) + " | " + timeStr + " | " + startComment + "\n").toStdString().c_str());
    }else{
      file.write((" Stop Run | " + QString::number(runID) + " | " + timeStr + " | " + stopComment).toStdString().c_str());
    }

    file.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot write the run record " + file.fileName() + " : " + file.errorString() + "</b></font>");
  }


  QFile fileCSV(csvPath);

  if( fileCSV.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){

    QTextStream out(&fileCSV);

    if( isStartRun){
      out << QString::number(runID) + "," + timeStr + "," + startComment;
    }else{
      out << "," + timeStr + "," + stopComment;
    }

    fileCSV.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot write the run record " + fileCSV.fileName() + " : " + fileCSV.errorString() + "</b></font>");
  }

}

/// Second half of the stop row. Split from WriteRunTimeStampDat() so the stop time and comment
/// reach the disk BEFORE the drain loop -- which is the part that can hang or be killed -- while
/// the drain outcome, known only after it, still lands on the same line.
/// .dat is free-form, so the note only appears when there is one. .csv is parsed by column, so
/// the field is always written: runID,startTime,startComment,stopTime,stopComment,drainWarning.
/// A row left short is then readable as "this run never finished", instead of being lost.
void MainWindow::CloseRunTimeStampRow(const QString & note){

  QFile file(RunTimeStampPath("dat"));
  if( file.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){
    file.write((note.isEmpty() ? QString("\n") : " | " + note + "\n").toStdString().c_str());
    file.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot finish the run record " + file.fileName() + " : " + file.errorString() + "</b></font>");
  }

  QFile fileCSV(RunTimeStampPath("csv"));
  if( fileCSV.open(QIODevice::Text | QIODevice::WriteOnly | QIODevice::Append) ){
    QTextStream out(&fileCSV);
    out << "," + note + "\n";
    fileCSV.close();
  }else{
    LogMsg("<font style=\"color: red;\"><b>Cannot finish the run record " + fileCSV.fileName() + " : " + fileCSV.errorString() + "</b></font>");
  }

}

/// The run record lives next to the raw data, except on solaris-daq itself where that path has
/// no /data_raw level. Shared by the two writers above so the convention is stated once.
/// In the raw-data folder, which UpdateDataPaths() keeps in step with expName (and the solaris-daq layout).
QString MainWindow::RunTimeStampPath(const QString & ext) const {
  return rawDataPath + "RunTimeStamp." + ext;
}

/// The three copies of this all did new + deleteLater and then read lineEdit->text() after
/// exec() returned -- safe only because deleteLater has not been serviced yet. On the stack the
/// dialog and its children die at the closing brace instead, after the text has been taken.
bool MainWindow::AskRunComment(const QString & title, const QString & labelHtml, QString & text){

  QDialog dOpen(this);
  dOpen.setWindowTitle(title);
  dOpen.setWindowFlags(Qt::Dialog | Qt::WindowTitleHint | Qt::CustomizeWindowHint);
  dOpen.setMinimumWidth(600);

  QGridLayout * vlayout  = new QGridLayout(&dOpen);
  QLabel * label         = new QLabel(labelHtml, &dOpen);
  QLineEdit * lineEdit   = new QLineEdit(&dOpen);
  QPushButton * button1  = new QPushButton("OK", &dOpen);
  QPushButton * button2  = new QPushButton("Cancel", &dOpen);

  vlayout->addWidget(label, 0, 0, 1, 2);
  vlayout->addWidget(lineEdit, 1, 0, 1, 2);
  vlayout->addWidget(button1, 2, 0);
  vlayout->addWidget(button2, 2, 1);

  connect(button1, &QPushButton::clicked, &dOpen, &QDialog::accept);
  connect(button2, &QPushButton::clicked, &dOpen, &QDialog::reject);

  if( dOpen.exec() != QDialog::Accepted ) return false;
  text = lineEdit->text();
  return true;
}

void MainWindow::AppendComment(){

  //if Started ACQ, append Comment, if ACQ stopped, disbale

  if( !chkSaveRun->isChecked() ) return;

  if( !AskRunComment("Append Run Comment",
                     "Enter Append Run comment for <font style=\"color : red;\">Run-" + runIDStr + "</font> : ",
                     appendComment) ) return;

  if( appendComment == "") return;

  appendComment = QDateTime::currentDateTime().toString("[MM.dd hh:mm:ss]") + appendComment;

  AppendElog(appendComment);

  leRunComment->setText("Append Comment: " + appendComment);

  if( influx ){
    influx->ClearDataPointsBuffer();
    influx->AddDataPoint(RunIDLine(true, runID, expName, appendComment));
    influx->WriteData(DatabaseName.toStdString());
  }

}
