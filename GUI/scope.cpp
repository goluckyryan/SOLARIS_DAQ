#include "scope.h"

#include <QValueAxis>
#include <QRandomGenerator>
#include <QGroupBox>
#include <QStandardItemModel>
#include <QLabel>
#include <QHBoxLayout>

#define MaxDisplayTraceDataLength 2000 //data point, 
#define MiniTraceUpdateTimeSec 0.1

Scope::Scope(DigiManager *digiManager, unsigned int nDigi, QMainWindow *parent) : QMainWindow(parent){
  this->digiManager = digiManager;
  this->nDigi = nDigi;
  if( nDigi > MaxNumberOfDigitizer ) {
    this->nDigi = MaxNumberOfDigitizer;
    qDebug() << "Please increase the MaxNumberOfChannel";
  }

  setWindowTitle("Scope");
  setGeometry(0, 0, 1000, 800);  
  setWindowFlags( this->windowFlags() & ~Qt::WindowCloseButtonHint );

  allowChange = false;
  originalValueSet = false;

  /// cbScopeDigi->setCurrentIndex() below fires ChangeDigitizer() before the bottom row is built,
  /// so everything that touches sbTraceIdx must tolerate it being null.
  sbTraceIdx = nullptr;
  lbTraceIdx = nullptr;

  plot = new Trace();
  for( int i = 0; i < 6; i++) {
    dataTrace[i] = new QLineSeries();
    dataTrace[i]->setName("Trace " + QString::number(i));
    for(int j = 0; j < 100; j ++) dataTrace[i]->append(40*j, QRandomGenerator::global()->bounded(8000) + 8000);
    plot->addSeries(dataTrace[i]);
  }

  dataTrace[0]->setPen(QPen(Qt::red, 2));
  dataTrace[1]->setPen(QPen(Qt::blue, 2));
  dataTrace[2]->setPen(QPen(Qt::darkRed, 1));
  dataTrace[3]->setPen(QPen(Qt::darkYellow, 1));
  dataTrace[4]->setPen(QPen(Qt::darkGreen, 1));
  dataTrace[5]->setPen(QPen(Qt::darkBlue, 1));

  plot->setAnimationDuration(1); // msec
  plot->setAnimationOptions(QChart::NoAnimation);
  plot->createDefaultAxes(); /// this must be after addSeries();
  /// this must be after createDefaultAxes();
  QValueAxis * yaxis = qobject_cast<QValueAxis*> (plot->axes(Qt::Vertical).first());
  QValueAxis * xaxis = qobject_cast<QValueAxis*> (plot->axes(Qt::Horizontal).first());
  yaxis->setTickCount(6);
  yaxis->setTickInterval(16384);
  yaxis->setRange(-16384, 65536);
  yaxis->setLabelFormat("%.0f");

  xaxis->setRange(0, 5000);
  xaxis->setTickCount(11);
  xaxis->setLabelFormat("%.0f");
  xaxis->setTitleText("Time [ns]");

  updateTraceThread = new TimingThread();
  updateTraceThread->SetWaitTimeSec(MiniTraceUpdateTimeSec);
  connect(updateTraceThread, &TimingThread::TimeUp, this, &Scope::UpdateScope);
  
  //*================ add Widgets
  int rowID = -1;
  QWidget * layoutWidget = new QWidget(this);
  setCentralWidget(layoutWidget);
  QGridLayout * layout = new QGridLayout(layoutWidget);
  layoutWidget->setLayout(layout);

  //------------ Digitizer + channel selection
  rowID ++;
  cbScopeDigi = new RComboBox(this);
  cbScopeCh = new RComboBox(this);
  layout->addWidget(cbScopeDigi, rowID, 0);
  layout->addWidget(cbScopeCh, rowID, 1);

  allowChange = false;
  cbScopeDigi->clear(); ///this will also trigger RComboBox::currentIndexChanged
  cbScopeCh->clear();
  for( unsigned int i = 0 ; i < nDigi; i++) {
    cbScopeDigi->addItem("Digi-" + QString::number(digiManager->GetSerialNumber(i)), i);
  }
  cbScopeDigi->setCurrentIndex(1);
  allowChange = true;

  connect(cbScopeDigi, &RComboBox::currentIndexChanged, this, &Scope::ChangeDigitizer);

  connect(cbScopeCh, &RComboBox::currentIndexChanged, this, [=](){
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    ReadScopeSettings();
    int prevCh = oldCh;
    /// One change-log entry for the switch: the restore plus the four settings the scope needs on
    /// the new channel. P36, master:13455f8.
    Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(iDigi), "Scope : change to ch-" + std::to_string(ch));
    RestoreSettings(false);
    if( digiManager->IsACQOn(iDigi)){
      digiManager->WriteValue(iDigi, PHA::CH::ChannelEnable, "False", prevCh);
      digiManager->WriteValue(iDigi, PHA::CH::ChannelEnable, "True", ch);
      digiManager->WriteValue(iDigi, PHA::CH::WaveSaving, "Always", ch);
      digiManager->WriteValue(iDigi, PHA::CH::WaveTriggerSource, "ChSelfTrigger", ch);
    }

  });

  bnScopeReset = new QPushButton("ReProgram Channels", this);
  layout->addWidget(bnScopeReset, rowID, 2);
  connect(bnScopeReset, &QPushButton::clicked, this, [=](){
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    if( !digiManager->GetDigitizer(iDigi) ) return;
    /// The group must be opened BEFORE ProgramChannels and it is the ReadAllSettings() below that
    /// makes its diff honest: ProgramChannels writes through the raw-string overload, which does
    /// not touch settings memory, so the comparison only sees the new values once memory is
    /// re-read from the board. Ends at the closing of this scope, after that re-read. P36.
    Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(iDigi), "Scope : re-program channels to default");
    digiManager->GetDigitizer(iDigi)->ProgramChannels();

    /// ProgramChannels() writes through the raw-string WriteValue(const char *, ...) overload,
    /// which does NOT update the in-memory settings cache -- only the Reg overload does. Without
    /// this re-read the cache still holds the pre-reprogram values, and everything downstream
    /// believes them: ReadScopeSettings() below only reads memory, the panels this notifies read
    /// memory, and worst of all StartACQ()'s per-run SaveSettingsToFile() would record the OLD
    /// configuration next to the raw data while the board ran the new one.
    /// DigiSettingsPanel::SetDefaultPHASettigns() already does this via RefreshSettings().
    digiManager->ReadAllSettings(iDigi);

    //SendLogMsg("Reset Digi-" + QString::number(digiManager->GetSerialNumber(iDigi)) + " and Set Default PHA.");
    ReadScopeSettings();
    UpdateOtherPanels();
    SendLogMsg("Re-program all Channels to default PHA settings");
  });

  bnScopeReadSettings = new QPushButton("Read Ch. Settings", this);
  layout->addWidget(bnScopeReadSettings, rowID, 3);
  connect(bnScopeReadSettings, &QPushButton::clicked, this, [=](){
    if( !allowChange ) return;
    ReadScopeSettings();
    UpdateOtherPanels();
  });

  //TODO----- add copy settings and paste settings
  chkSetAllChannel = new QCheckBox("apply to all channels", this);
  layout->addWidget(chkSetAllChannel, rowID, 4);

  //------------ Probe selection
  rowID ++;

  //TODO --- add None for probel selection
  cbAnaProbe[0] = new RComboBox(this);
  cbAnaProbe[1] = new RComboBox(this);
  cbDigProbe[0] = new RComboBox(this);
  cbDigProbe[1] = new RComboBox(this);
  cbDigProbe[2] = new RComboBox(this);
  cbDigProbe[3] = new RComboBox(this);

  connect(cbAnaProbe[0], &RComboBox::currentIndexChanged, this, [=](){ this->ProbeChange(cbAnaProbe, 2);});
  connect(cbAnaProbe[1], &RComboBox::currentIndexChanged, this, [=](){ this->ProbeChange(cbAnaProbe, 2);});

  connect(cbAnaProbe[0], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digiManager->WriteValue(iDigi, anaProbeList[0], (cbAnaProbe[0]->currentData()).toString().toStdString(), ch);
  });
  
  connect(cbAnaProbe[1], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digiManager->WriteValue(iDigi, anaProbeList[1], (cbAnaProbe[1]->currentData()).toString().toStdString(), ch);
  });

  connect(cbDigProbe[0], &RComboBox::currentIndexChanged, this, [=](){ this->ProbeChange(cbDigProbe, 4);});
  connect(cbDigProbe[1], &RComboBox::currentIndexChanged, this, [=](){ this->ProbeChange(cbDigProbe, 4);});
  connect(cbDigProbe[2], &RComboBox::currentIndexChanged, this, [=](){ this->ProbeChange(cbDigProbe, 4);});
  connect(cbDigProbe[3], &RComboBox::currentIndexChanged, this, [=](){ this->ProbeChange(cbDigProbe, 4);});

  connect(cbDigProbe[0], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digiManager->WriteValue(iDigi, digiProbeList[0], (cbDigProbe[0]->currentData()).toString().toStdString(), ch);
  });
  connect(cbDigProbe[1], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digiManager->WriteValue(iDigi, digiProbeList[1], (cbDigProbe[1]->currentData()).toString().toStdString(), ch);
  });
  connect(cbDigProbe[2], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digiManager->WriteValue(iDigi, digiProbeList[2], (cbDigProbe[2]->currentData()).toString().toStdString(), ch);
  });
  connect(cbDigProbe[3], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digiManager->WriteValue(iDigi, digiProbeList[3], (cbDigProbe[3]->currentData()).toString().toStdString(), ch);
  });

  layout->addWidget(cbAnaProbe[0], rowID, 0);
  layout->addWidget(cbAnaProbe[1], rowID, 1);

  layout->addWidget(cbDigProbe[0], rowID, 2);
  layout->addWidget(cbDigProbe[1], rowID, 3);
  layout->addWidget(cbDigProbe[2], rowID, 4);
  layout->addWidget(cbDigProbe[3], rowID, 5);

  for( int i = 0; i < 6; i++) layout->setColumnStretch(i, 1);

  rowID ++;

  {//------------ wave settings
    settingBox = new QGroupBox("Channel Settings (need ACQ stop)", this);
    layout->addWidget(settingBox, rowID, 0, 1, 6);

    bLayout = new QGridLayout(settingBox);
    bLayout->setSpacing(0);

    if( digiManager->GetFPGAType(0) == DPPType::PHA ) SetupPHA();
    
    if( digiManager->GetFPGAType(0) == DPPType::PSD ) SetupPSD();

  }

  //Trigger the ChangeDigitizer()
  cbScopeDigi->setCurrentIndex(0);
  cbScopeCh->setCurrentIndex(1);
  cbScopeCh->setCurrentIndex(0);

  //------------ plot view
  rowID ++;
  TraceView * plotView = new TraceView(plot);
  plotView->setRenderHints(QPainter::Antialiasing);
  layout->addWidget(plotView, rowID, 0, 1, 6);

  //------------- Key binding
  rowID ++;
  QLabel * lbhints = new QLabel("Type 'r' to restore view, '+/-' Zoom in/out, arrow key to pan.", this);
  layout->addWidget(lbhints, rowID, 0, 1, 4);
  
  QLabel * lbinfo = new QLabel("Trace update every " + QString::number(updateTraceThread->GetWaitTimeinSec()) + " sec.", this);
  lbinfo->setAlignment(Qt::AlignRight);
  layout->addWidget(lbinfo, rowID, 5);

  rowID ++;
  QLabel * lbinfo2 = new QLabel("Maximum time range is " + QString::number(MaxDisplayTraceDataLength * PHA::TraceStep) + " ns due to processing speed.", this);
  layout->addWidget(lbinfo2, rowID, 0, 1, 5);

  //------------ close button
  rowID ++;
  bnScopeStart = new QPushButton("Start", this);
  layout->addWidget(bnScopeStart, rowID, 0);
  bnScopeStart->setEnabled(true);
  connect(bnScopeStart, &QPushButton::clicked, this, [=](){this->StartScope();});

  bnScopeStop = new QPushButton("Stop", this);
  layout->addWidget(bnScopeStop, rowID, 1);
  bnScopeStop->setEnabled(false);
  connect(bnScopeStop, &QPushButton::clicked, this, &Scope::StopScope);

  QLabel * lbTriggerRate = new QLabel("Trigger Rate [Hz] : ", this);
  lbTriggerRate->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(lbTriggerRate, rowID, 2);

  leTriggerRate = new QLineEdit(this);
  leTriggerRate->setAlignment(Qt::AlignRight);
  leTriggerRate->setReadOnly(true);
  layout->addWidget(leTriggerRate, rowID, 3);

  //------------ buffered trace browser
  QWidget * traceBrowser = new QWidget(this);
  QHBoxLayout * tbLayout = new QHBoxLayout(traceBrowser);
  tbLayout->setContentsMargins(0, 0, 0, 0);

  lbTraceIdx = new QLabel("Buffered Trace : ", traceBrowser);
  lbTraceIdx->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  tbLayout->addWidget(lbTraceIdx);

  sbTraceIdx = new QSpinBox(traceBrowser);
  sbTraceIdx->setToolTip("0 = latest trace in the ring buffer, larger = older.\nUsable only when the scope is stopped.");
  sbTraceIdx->setEnabled(false);
  tbLayout->addWidget(sbTraceIdx);
  layout->addWidget(traceBrowser, rowID, 4);

  connect(sbTraceIdx, &QSpinBox::valueChanged, this, &Scope::DrawTraceFromBuffer);

  QPushButton * bnClose = new QPushButton("Close", this);
  layout->addWidget(bnClose, rowID, 5);
  connect(bnClose, &QPushButton::clicked, this, &Scope::close);

  show();

  //StartScope();

  UpdateSettingsFromMemeory();

  oldDigi = cbScopeDigi->currentIndex();
  oldCh = cbScopeCh->currentIndex();;
  waveSaving = digiManager->ReadValue(oldDigi, PHA::CH::WaveSaving, oldCh);
  waveTriggerSource = digiManager->ReadValue(oldDigi, PHA::CH::WaveTriggerSource, oldCh);
  clockSource = digiManager->ReadValue(oldDigi, PHA::DIG::ClockSource);
  startSource = digiManager->ReadValue(oldDigi, PHA::DIG::StartSource);
  syncOutMode = digiManager->ReadValue(oldDigi, PHA::DIG::SyncOutMode);

  for( int ch2 = 0 ; ch2 < digiManager->GetNChannels(oldDigi); ch2 ++){
    channelEnable[oldDigi][ch2] = digiManager->ReadValue(oldDigi, PHA::CH::ChannelEnable, ch2);
  }
  originalValueSet = true;

  RefreshTraceBrowser();
}

Scope::~Scope(){
  printf("------- %s \n", __func__);
  StopScope();
  updateTraceThread->Stop();
  updateTraceThread->wait();
  delete updateTraceThread;
  for( int i = 0; i < 6; i++) delete dataTrace[i];
  delete plot;
  printf("------- end of %s \n", __func__);
}

void Scope::ChangeDigitizer(){

  int index = cbScopeDigi->currentIndex();
  if( index == -1 ) return;
  allowChange = false;

  cbScopeCh->clear();
  for( int i = 0; i < digiManager->GetNChannels(index); i++){
    cbScopeCh->addItem("ch-" + QString::number(i), i);
  }
  cbScopeCh->setCurrentIndex(0);

  anaProbeList.clear();
  digiProbeList.clear();
  if( digiManager->GetFPGAType(index) == DPPType::PHA ) {
    anaProbeList.push_back(PHA::CH::WaveAnalogProbe0);
    anaProbeList.push_back(PHA::CH::WaveAnalogProbe1);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe0);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe1);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe2);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe3);
  } 
  if( digiManager->GetFPGAType(index) == DPPType::PSD){
    anaProbeList.push_back(PSD::CH::WaveAnalogProbe0);
    anaProbeList.push_back(PSD::CH::WaveAnalogProbe1);
    digiProbeList.push_back(PSD::CH::WaveDigitalProbe0);
    digiProbeList.push_back(PSD::CH::WaveDigitalProbe1);
    digiProbeList.push_back(PSD::CH::WaveDigitalProbe2);
    digiProbeList.push_back(PSD::CH::WaveDigitalProbe3);
  }

  cbAnaProbe[0]->clear();
  cbAnaProbe[1]->clear();

  for( int i = 0; i < (int) anaProbeList[0].GetAnswers().size(); i++ ) {
    cbAnaProbe[0]->addItem(QString::fromStdString((anaProbeList[0].GetAnswers())[i].second), 
                          QString::fromStdString((anaProbeList[0].GetAnswers())[i].first));
  }
  for( int i = 0; i < cbAnaProbe[0]->count() ; i++) cbAnaProbe[1]->addItem(cbAnaProbe[0]->itemText(i), cbAnaProbe[0]->itemData(i));

  cbDigProbe[0]->clear();
  cbDigProbe[1]->clear();
  cbDigProbe[2]->clear();
  cbDigProbe[3]->clear();
  for( int i = 0; i < (int) digiProbeList[0].GetAnswers().size(); i++ ) {
    cbDigProbe[0]->addItem(QString::fromStdString((digiProbeList[0].GetAnswers())[i].second), 
                          QString::fromStdString((digiProbeList[0].GetAnswers())[i].first));
  }
  for( int i = 0; i < cbDigProbe[0]->count() ; i++) {
    cbDigProbe[1]->addItem(cbDigProbe[0]->itemText(i), cbDigProbe[0]->itemData(i));
    cbDigProbe[2]->addItem(cbDigProbe[0]->itemText(i), cbDigProbe[0]->itemData(i));
    cbDigProbe[3]->addItem(cbDigProbe[0]->itemText(i), cbDigProbe[0]->itemData(i));
  }

  if( digiManager->GetFPGAType(index) == DPPType::PHA ) SetupPHA();

  if( digiManager->GetFPGAType(index) == DPPType::PSD ) SetupPSD();


  ReadScopeSettings();

  if( digiManager->IsACQOn(index) ){
    Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(index), "Scope : change to this board");
    digiManager->WriteValue(index, PHA::CH::ChannelEnable, "False", -1);
    digiManager->WriteValue(index, PHA::CH::ChannelEnable, "True", cbScopeCh->currentIndex());
  }
  allowChange = true;

  RefreshTraceBrowser(); // this board has its own ring buffer
}

void Scope::CleanUpSettingsGroupBox(){
  QList<QLabel *> labelChildren1 = settingBox->findChildren<QLabel *>();
  for( int i = 0; i < labelChildren1.size(); i++) delete labelChildren1[i];
  
  QList<RComboBox *> labelChildren2 = settingBox->findChildren<RComboBox *>();
  for( int i = 0; i < labelChildren2.size(); i++) delete labelChildren2[i];
  
  QList<RSpinBox *> labelChildren3 = settingBox->findChildren<RSpinBox *>();
  for( int i = 0; i < labelChildren3.size(); i++) delete labelChildren3[i];
}

void Scope::SetupPHA(){

  CleanUpSettingsGroupBox();

  ScopeMakeSpinBox(sbRL, "Record Lenght [ns] ", bLayout, 0, 0, PHA::CH::RecordLength);
  ScopeMakeSpinBox(sbThreshold, "Threshold [LSB] ", bLayout, 0, 2, PHA::CH::TriggerThreshold);
  ScopeMakeComoBox(cbPolarity, "Polarity ", bLayout, 0, 4, PHA::CH::Polarity);
  ScopeMakeComoBox(cbWaveRes, "Wave Re. ", bLayout, 0, 6, PHA::CH::WaveResolution);

  //------------------ next row
  ScopeMakeSpinBox(sbPT, "Pre Trigger [ns] ", bLayout, 1, 0, PHA::CH::PreTrigger);
  ScopeMakeSpinBox(sbDCOffset, "DC offset [%] ", bLayout, 1, 2,  PHA::CH::DC_Offset);
  ScopeMakeSpinBox(sbTimeRiseTime, "Trigger Rise Time [ns] ", bLayout, 1, 4, PHA::CH::TimeFilterRiseTime);
  ScopeMakeSpinBox(sbTimeGuard, "Trigger Guard [ns] ", bLayout, 1, 6, PHA::CH::TimeFilterRetriggerGuard);

  //----------------- next row
  ScopeMakeSpinBox(sbTrapRiseTime, "Trap. Rise Time [ns] ", bLayout, 2, 0, PHA::CH::EnergyFilterRiseTime);
  ScopeMakeSpinBox(sbTrapFlatTop, "Trap. Flat Top [ns] ", bLayout, 2, 2, PHA::CH::EnergyFilterFlatTop);
  ScopeMakeSpinBox(sbTrapPoleZero, "Trap. Pole Zero [ns] ", bLayout, 2, 4, PHA::CH::EnergyFilterPoleZero);
  ScopeMakeSpinBox(sbEnergyFineGain, "Energy Fine Gain ", bLayout, 2, 6, PHA::CH::EnergyFilterFineGain);

  //----------------- next row
  ScopeMakeSpinBox(sbTrapPeaking, "Trap. Peaking [%] ", bLayout, 3, 0, PHA::CH::EnergyFilterPeakingPosition);
  ScopeMakeComoBox(cbTrapPeakAvg, "Trap. Peaking ", bLayout, 3, 2, PHA::CH::EnergyFilterPeakingAvg);
  ScopeMakeSpinBox(sbBaselineGuard, "Baseline Guard [ns] ", bLayout, 3, 4, PHA::CH::EnergyFilterBaselineGuard);
  ScopeMakeComoBox(cbBaselineAvg, "Baseline Avg ", bLayout, 3, 6, PHA::CH::EnergyFilterBaselineAvg);

  //----------------- next row
  ScopeMakeSpinBox(sbPileUpGuard, "Pile-up Guard [ns] ", bLayout, 4, 0, PHA::CH::EnergyFilterPileUpGuard);
  ScopeMakeComoBox(cbLowFreqFilter, "Low Freq. Filter ", bLayout, 4, 2, PHA::CH::EnergyFilterLowFreqFilter);

}

void Scope::SetupPSD(){

  CleanUpSettingsGroupBox();

  ScopeMakeSpinBox(sbRL, "Record Lenght [ns] ", bLayout, 0, 0, PSD::CH::RecordLength);
  ScopeMakeSpinBox(sbThreshold, "Threshold [LSB] ", bLayout, 0, 2, PSD::CH::TriggerThreshold);
  ScopeMakeComoBox(cbPolarity, "Polarity ", bLayout, 0, 4, PSD::CH::Polarity);
  ScopeMakeComoBox(cbWaveRes, "Wave Re. ", bLayout, 0, 6, PSD::CH::WaveResolution);

  //------------------ next row
  ScopeMakeSpinBox(sbPT, "Pre Trigger [ns] ", bLayout, 1, 0, PSD::CH::PreTrigger);
  ScopeMakeSpinBox(sbDCOffset, "DC offset [%] ", bLayout, 1, 2,  PSD::CH::DC_Offset);
  ScopeMakeComoBox(cbbADCInputBaselineAvg, "ADC BL Avg. ", bLayout, 1, 4, PSD::CH::ADCInputBaselineAvg);
  ScopeMakeSpinBox(spbADCInputBaselineGuard, "ADC BL Guard [ns] ", bLayout, 1, 6, PSD::CH::ADCInputBaselineGuard);

  //------------------ next row
  ScopeMakeSpinBox(spbCFDDelay, "CFD Delay [ns] ", bLayout, 2, 0, PSD::CH::CFDDelay);
  ScopeMakeSpinBox(spbCFDFraction, "CFD Frac. [%] ", bLayout, 2, 2, PSD::CH::CFDFraction);
  ScopeMakeComoBox(cbbSmoothingFactor, "Smoothing ", bLayout, 2, 4, PSD::CH::SmoothingFactor);
  ScopeMakeSpinBox(spbAbsBaseline, "Abs. BL ", bLayout, 2, 6, PSD::CH::AbsoluteBaseline);

  //------------------ next row
  ScopeMakeComoBox(cbbTriggerFilter, "Trig. Filter ", bLayout, 3, 0, PSD::CH::TriggerFilterSelection);
  ScopeMakeComoBox(cbbTimeFilterSmoothing, "Trig. Smooth ", bLayout, 3, 2, PSD::CH::TimeFilterSmoothing);
  ScopeMakeSpinBox(spbTimeFilterReTriggerGuard, "Trig. Guard [ns] ", bLayout, 3, 4, PSD::CH::TimeFilterRetriggerGuard);
  ScopeMakeSpinBox(spbPileupGap, "PileUp Gap [ns] ", bLayout, 3, 6, PSD::CH::PileupGap);

  //------------------ next row
  ScopeMakeSpinBox(spbGateLong, "Long Gate [ns] ", bLayout, 4, 0, PSD::CH::GateLongLength);
  ScopeMakeSpinBox(spbGateShort, "Short Gate [ns] ", bLayout, 4, 2, PSD::CH::GateShortLength);
  ScopeMakeSpinBox(spbGateOffset, "Gate offset [ns] ", bLayout, 4, 4, PSD::CH::GateOffset);
  ScopeMakeComoBox(cbbEnergyGain, "Energy Gain ", bLayout, 4, 6, PSD::CH::EnergyGain);


}

void Scope::ReadScopeSettings(){

  if( !isVisible() ) return;

  int iDigi = cbScopeDigi->currentIndex();
  if( digiManager->IsDummy(iDigi) || !digiManager->IsDigiConnected(iDigi)) return;

  UpdateSettingsFromMemeory();

}

void Scope::UpdateSettingsFromMemeory(){
  if( !isVisible() ) return;

  printf("Scope::%s\n", __func__);

  int iDigi = cbScopeDigi->currentIndex();
  if( digiManager->IsDummy(iDigi) || !digiManager->IsDigiConnected(iDigi)) return;

  allowChange = false;

  int ch = cbScopeCh->currentIndex();

  for( int i = 0 ; i < 2; i++){
    if( digiManager->GetFPGAType(iDigi) == DPPType::PHA ) ScopeReadComboBoxValue(iDigi, ch, cbAnaProbe[i], PHA::CH::AnalogProbe[i]);
    if( digiManager->GetFPGAType(iDigi) == DPPType::PSD ) ScopeReadComboBoxValue(iDigi, ch, cbAnaProbe[i], PSD::CH::AnalogProbe[i]);
  }

  for( int i = 0 ; i < 4; i++){
    if( digiManager->GetFPGAType(iDigi) == DPPType::PHA )  ScopeReadComboBoxValue(iDigi, ch, cbDigProbe[i], PHA::CH::DigitalProbe[i]);
    if( digiManager->GetFPGAType(iDigi) == DPPType::PSD )  ScopeReadComboBoxValue(iDigi, ch, cbDigProbe[i], PSD::CH::DigitalProbe[i]);
  }

  if(  digiManager->GetFPGAType(iDigi) == DPPType::PHA ){
    ScopeReadComboBoxValue(iDigi, ch, cbPolarity, PHA::CH::Polarity);
    ScopeReadComboBoxValue(iDigi, ch, cbWaveRes, PHA::CH::WaveResolution);
    ScopeReadComboBoxValue(iDigi, ch, cbTrapPeakAvg, PHA::CH::EnergyFilterPeakingAvg);
    ScopeReadComboBoxValue(iDigi, ch, cbBaselineAvg, PHA::CH::EnergyFilterBaselineAvg);
    ScopeReadComboBoxValue(iDigi, ch, cbLowFreqFilter, PHA::CH::EnergyFilterLowFreqFilter);

    ScopeReadSpinBoxValue(iDigi, ch, sbRL, PHA::CH::RecordLength);
    ScopeReadSpinBoxValue(iDigi, ch, sbPT, PHA::CH::PreTrigger);
    ScopeReadSpinBoxValue(iDigi, ch, sbDCOffset, PHA::CH::DC_Offset);
    ScopeReadSpinBoxValue(iDigi, ch, sbThreshold, PHA::CH::TriggerThreshold);
    ScopeReadSpinBoxValue(iDigi, ch, sbTimeRiseTime, PHA::CH::TimeFilterRiseTime);
    ScopeReadSpinBoxValue(iDigi, ch, sbTimeGuard, PHA::CH::TimeFilterRetriggerGuard);
    ScopeReadSpinBoxValue(iDigi, ch, sbTrapRiseTime, PHA::CH::EnergyFilterRiseTime);
    ScopeReadSpinBoxValue(iDigi, ch, sbTrapFlatTop, PHA::CH::EnergyFilterFlatTop);
    ScopeReadSpinBoxValue(iDigi, ch, sbTrapPoleZero, PHA::CH::EnergyFilterPoleZero);
    ScopeReadSpinBoxValue(iDigi, ch, sbEnergyFineGain, PHA::CH::EnergyFilterFineGain);
    ScopeReadSpinBoxValue(iDigi, ch, sbTrapPeaking, PHA::CH::EnergyFilterPeakingPosition);
    ScopeReadSpinBoxValue(iDigi, ch, sbBaselineGuard, PHA::CH::EnergyFilterBaselineGuard);
    ScopeReadSpinBoxValue(iDigi, ch, sbPileUpGuard, PHA::CH::EnergyFilterPileUpGuard);

    sbRL->setStyleSheet("");
    sbPT->setStyleSheet("");
    sbThreshold->setStyleSheet("");
    sbTimeRiseTime->setStyleSheet("");
    sbTimeGuard->setStyleSheet("");
    sbTrapRiseTime->setStyleSheet("");
    sbTrapFlatTop->setStyleSheet("");
    sbTrapPoleZero->setStyleSheet("");
    sbEnergyFineGain->setStyleSheet("");
    sbTrapPeaking->setStyleSheet("");
    sbBaselineGuard->setStyleSheet("");
    sbPileUpGuard->setStyleSheet("");
  }

  if(  digiManager->GetFPGAType(iDigi) == DPPType::PSD ){

    ScopeReadComboBoxValue(iDigi, ch, cbPolarity, PSD::CH::Polarity);
    ScopeReadComboBoxValue(iDigi, ch, cbWaveRes, PSD::CH::WaveResolution);
    ScopeReadComboBoxValue(iDigi, ch, cbbADCInputBaselineAvg, PSD::CH::ADCInputBaselineAvg);
    ScopeReadComboBoxValue(iDigi, ch, cbbSmoothingFactor,  PSD::CH::SmoothingFactor);
    ScopeReadComboBoxValue(iDigi, ch, cbbTriggerFilter,  PSD::CH::TriggerFilterSelection);
    ScopeReadComboBoxValue(iDigi, ch, cbbTimeFilterSmoothing, PSD::CH::TimeFilterSmoothing);
    ScopeReadComboBoxValue(iDigi, ch, cbbEnergyGain, PSD::CH::EnergyGain);


    ScopeReadSpinBoxValue(iDigi, ch, sbRL, PSD::CH::RecordLength);
    ScopeReadSpinBoxValue(iDigi, ch, sbThreshold,  PSD::CH::TriggerThreshold);
    ScopeReadSpinBoxValue(iDigi, ch, sbPT,  PSD::CH::PreTrigger);
    ScopeReadSpinBoxValue(iDigi, ch, sbDCOffset,  PSD::CH::DC_Offset);
    ScopeReadSpinBoxValue(iDigi, ch, spbADCInputBaselineGuard,  PSD::CH::ADCInputBaselineGuard);
    ScopeReadSpinBoxValue(iDigi, ch, spbCFDDelay,  PSD::CH::CFDDelay);
    ScopeReadSpinBoxValue(iDigi, ch, spbCFDFraction, PSD::CH::CFDFraction);
    ScopeReadSpinBoxValue(iDigi, ch, spbAbsBaseline,  PSD::CH::AbsoluteBaseline);
    ScopeReadSpinBoxValue(iDigi, ch, spbTimeFilterReTriggerGuard,  PSD::CH::TimeFilterRetriggerGuard);
    ScopeReadSpinBoxValue(iDigi, ch, spbPileupGap,  PSD::CH::PileupGap);
    ScopeReadSpinBoxValue(iDigi, ch, spbGateLong, PSD::CH::GateLongLength);
    ScopeReadSpinBoxValue(iDigi, ch, spbGateShort, PSD::CH::GateShortLength);
    ScopeReadSpinBoxValue(iDigi, ch, spbGateOffset, PSD::CH::GateOffset);

    cbPolarity->setStyleSheet("");
    cbWaveRes->setStyleSheet("");
    cbbADCInputBaselineAvg->setStyleSheet("");
    cbbSmoothingFactor->setStyleSheet("");
    cbbTriggerFilter->setStyleSheet("");
    cbbTimeFilterSmoothing->setStyleSheet("");
    cbbEnergyGain->setStyleSheet("");

    sbRL->setStyleSheet("");
    sbThreshold->setStyleSheet("");
    sbPT->setStyleSheet("");
    sbDCOffset->setStyleSheet("");
    spbADCInputBaselineGuard->setStyleSheet("");
    spbCFDDelay->setStyleSheet("");
    spbCFDFraction->setStyleSheet("");
    spbAbsBaseline->setStyleSheet("");
    spbTimeFilterReTriggerGuard->setStyleSheet("");
    spbPileupGap->setStyleSheet("");
    spbGateLong->setStyleSheet("");
    spbGateShort->setStyleSheet("");
    spbGateOffset->setStyleSheet("");

  }

  // Update plot legend to match current probe selections
  for( int j = 0; j < 2; j++ ) dataTrace[j]->setName(cbAnaProbe[j]->currentText());
  for( int j = 0; j < 4; j++ ) dataTrace[j+2]->setName(cbDigProbe[j]->currentText());

  allowChange = true;
}

void Scope::RestoreSettings(bool changeBoard){

  if( !originalValueSet) return;
 
  //restore for old digi and old ch
  if( changeBoard ){
    digiManager->WriteValue(oldDigi, PHA::DIG::ClockSource, clockSource);
    digiManager->WriteValue(oldDigi, PHA::DIG::StartSource, startSource);
    digiManager->WriteValue(oldDigi, PHA::DIG::SyncOutMode, syncOutMode);
  }
  digiManager->WriteValue(oldDigi, PHA::CH::WaveSaving, waveSaving, oldCh);
  digiManager->WriteValue(oldDigi, PHA::CH::WaveTriggerSource, waveTriggerSource, oldCh);

  // back up data for new digi and ch
  int iDigi = cbScopeDigi->currentIndex();
  int ch = cbScopeCh->currentIndex();

  waveSaving = digiManager->ReadValueFromCache(iDigi, PHA::CH::WaveSaving, ch);
  waveTriggerSource = digiManager->ReadValueFromCache(iDigi, PHA::CH::WaveTriggerSource, ch);
  if( changeBoard ){
    clockSource = digiManager->ReadValueFromCache(iDigi, PHA::DIG::ClockSource);
    startSource = digiManager->ReadValueFromCache(iDigi, PHA::DIG::StartSource);
    syncOutMode = digiManager->ReadValueFromCache(iDigi, PHA::DIG::SyncOutMode);
  }
  oldDigi = iDigi;
  oldCh = ch;
}

void Scope::StartScope(){

  if( !digiManager ) return;

  for( int iDigi = 0 ; iDigi < nDigi; iDigi ++ ){

    /// continue, not return: a dummy at index 0 would otherwise abandon the whole loop and
    /// StartScope() would silently do nothing for every real board after it.
    if( digiManager->IsDummy(iDigi) ) continue;

    int ch = cbScopeCh->currentIndex();

    //*---- set digitizer to take full trace; since in scope mode, no data saving, speed would be fast (How fast?)
    //* when the input rate is faster than trigger rate, Digitizer will stop data taking.

    ReadScopeSettings();

    /// the settings are the same for PHA and PSD
    for( int ch2 = 0 ; ch2 < digiManager->GetNChannels(iDigi); ch2 ++){
      channelEnable[iDigi][ch2] = digiManager->ReadValue(iDigi, PHA::CH::ChannelEnable, ch2);
    }
    { /// the scope's temporary settings, logged as ONE entry (before the start); StopScope puts
      /// them back. Grouped per board, P36, master:13455f8.
      Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(iDigi), "Scope start (temporary settings, restored at stop)");

      digiManager->WriteValue(iDigi, PHA::CH::ChannelEnable, "False", -1);

      if( iDigi == cbScopeDigi->currentIndex() ){
        clockSource = digiManager->ReadValue(iDigi, PHA::DIG::ClockSource);
        startSource = digiManager->ReadValue(iDigi, PHA::DIG::StartSource);
        syncOutMode = digiManager->ReadValue(iDigi, PHA::DIG::SyncOutMode);
        waveSaving =  digiManager->ReadValue(iDigi, PHA::CH::WaveSaving, ch);
        waveTriggerSource = digiManager->ReadValue(iDigi, PHA::CH::WaveTriggerSource, ch);
        oldDigi = iDigi;
        oldCh = ch;

        digiManager->WriteValue(iDigi, PHA::CH::ChannelEnable, "True", ch);
        digiManager->WriteValue(iDigi, PHA::CH::WaveSaving, "Always", ch);
        digiManager->WriteValue(iDigi, PHA::CH::WaveTriggerSource, "ChSelfTrigger", ch);

        digiManager->WriteValue(iDigi, PHA::DIG::ClockSource, "Internal");
        digiManager->WriteValue(iDigi, PHA::DIG::StartSource, "SWcmd");
        digiManager->WriteValue(iDigi, PHA::DIG::SyncOutMode, "Disabled");

      }
    }

    /// drop the previous run's traces so the browser only ever shows this run. Safe here: the
    /// producer for this board is started by StartACQ() below, so nothing is writing to the ring yet.
    digiManager->GetTraceRingBuffer(iDigi).clear();

    digiManager->StartACQ(iDigi, DataFormat::ALL, false);

    updateTraceThread->start();
    scopeRunning = true;   /// StopScope() restores only if this is set -- see scope.h

    ScopeControlOnOff(false);
    emit TellSettingsPanelControlOnOff();
  }
  emit TellACQOnOff(true);
  allowChange = true;
}

void Scope::StopScope(){

  /// Only a RUNNING scope has anything to stop and restore. closeEvent() and the destructor call
  /// this too, and without the guard they wrote the backup taken at the last scope start back to
  /// the board -- e.g. WaveSaving and ChannelEnable of the scope channel, long after the user had
  /// changed them elsewhere. Now that a change log exists (P36) the same defect is worse than a
  /// stray write: it would also be logged as a change nobody asked for. master:13455f8.
  if( !scopeRunning ) return;

  printf("%s\n", __func__);

  updateTraceThread->Stop();
  updateTraceThread->wait();

  /// the settings are the same for PHA and PSD

  if(digiManager){
    for(int i = 0; i < nDigi; i++){
      if( digiManager->IsDummy(i) ) continue;

      /// No readDataThread[i]->Stop()/wait() here as on master: DigiManager owns the read threads
      /// now, and StopACQ() joins them.
      digiManager->StopACQ(i);
      /// the settings the scope borrowed, given back -- one entry per board. P36.
      Digitizer2Gen::ChangeGroup group(digiManager->GetDigitizer(i), "Scope stop (settings restored)");
      for( int ch2 = 0 ; ch2 < digiManager->GetNChannels(i); ch2 ++){
        digiManager->WriteValue(i, PHA::CH::ChannelEnable, channelEnable[i][ch2], ch2);
      }
      RestoreSettings(true);
    }
    
    emit TellACQOnOff(false);
  }

  scopeRunning = false;
  ScopeControlOnOff(true);
  emit TellSettingsPanelControlOnOff();

  allowChange = true;
}

void Scope::UpdateScope(){

  int iDigi = cbScopeDigi->currentIndex();
  int ch = cbScopeCh->currentIndex();
  const int waveRes = cbWaveRes->currentIndex();
  /// An empty or not-yet-populated combo gives currentIndex() == -1. Indexing a digitizer with -1
  /// is an out-of-bounds read and 1 << -1 is undefined; RefreshTraceBrowser() and
  /// DrawTraceFromBuffer() below already guard this and UpdateScope() was the one that did not.
  int sample2ns = PHA::TraceStep * (1 << (waveRes < 0 ? 0 : waveRes));

  emit UpdateScalar();

  if( iDigi < 0 || ch < 0 || !digiManager || !digiManager->GetDigitizer(iDigi) ) return;

  /// the settings are the same for PHA and PSD

  if( digiManager ){

    /// The trigger rate is a BLOCKING read on the GUI thread and the value it reports is, by the
    /// board's own definition, "triggers in the previous second" -- so it is refreshed once a second
    /// instead of every 0.1 s tick. master:7225b42. A new board, a new channel or a new run restarts
    /// the window and reads immediately, so the field never goes stale on a channel change.
    ///
    /// NOT ported from the same commit, deliberately:
    ///  * the "Accepted Rate" label. master reads digi->GetAcceptedCount(), which on THIS branch in
    ///    BROKER mode is the CLIENT ring -- capped at 1000 hits/channel per publish (HIT-CAP,
    ///    update_from_master.md 0b), so it would read a flat 10 kHz instead of the truth. And
    ///    DigiManager::GetScalarSnapshot() fills snap.acceptRate ONLY on the broker path, so sourcing
    ///    it from the snapshot would read 0.0 in standalone. The correct source differs per mode;
    ///    that is a feature, not a port. See update_from_master.md 7g.
    ///  * master's `scopeTs` member, which moves a 94.9 KB TraceSnapshot off the stack. Measured:
    ///    the full copy costs 0.0013 ms, so at a 0.1 s tick it is 0.001 % of the thread. Declined
    ///    as noise; the local copy also keeps the lap-check readable, which the member version
    ///    obscures.
    bool readTrig = false;
    if( iDigi != trigDigi || ch != trigCh || !trigTimer.isValid() ){
      trigDigi = iDigi; trigCh = ch;
      trigTimer.start();
      readTrig = true;
    }else if( trigTimer.elapsed() >= 1000 ){
      trigTimer.restart();
      readTrig = true;
    }
    std::string haha;
    if( readTrig ){
      haha = digiManager->ReadValue(iDigi, PHA::CH::SelfTrgRate, ch);
      leTriggerRate->setText(QString::fromStdString(haha));
      lastTrigRate = atoi(haha.c_str());
    }else{
      /// the last value read is still the current one -- the board cannot have changed it yet
      haha = QString::number(lastTrigRate).toStdString();
    }

    /// Take a private copy of the newest completed snapshot, slot (traceIdx - 1). The producer can
    /// lap us mid-copy, so re-read the write cursor afterwards and drop the frame if it reached our
    /// slot again. The check is entirely on this side - the producer pays nothing for it.
    /// The producer is the DAQ read thread in standalone mode and the BrokerClient subscription
    /// thread in broker mode; the lap check is the same for both.
    auto & traceRing = digiManager->GetTraceRingBuffer(iDigi);

    TraceSnapshot ts;
    unsigned int traceLength = 0;
    bool traceValid = false;

    unsigned long traceIdx = traceRing.index();
    if( traceIdx > 0 ){
      ts = traceRing.ref(traceIdx - 1);
      if( traceRing.index() - (traceIdx - 1) < traceRing.size() ){
        traceValid = true;
        traceLength = qMin((unsigned int) ts.traceLenght, (unsigned int) MaxDisplayTraceDataLength);
      }
    }

    if( atoi(haha.c_str()) == 0 || !traceValid ) {
      for( int j = 0; j < 6; j++){
        QVector<QPointF> points;
        for( unsigned int i = 0 ; i < traceLength; i++) points.append(QPointF(sample2ns * i , j > 1 ? 0 : (j+1)*1000));
        dataTrace[j]->replace(points);
      }
      plot->axes(Qt::Horizontal).first()->setRange(0, sample2ns * traceLength);
      return;
    }

    PlotSnapshot(ts, traceLength, sample2ns);

  }

}

void Scope::PlotSnapshot(const TraceSnapshot & ts, unsigned int traceLength, int sample2ns){

  for( int j = 0; j < 2; j++) {
    QVector<QPointF> points;
    for( unsigned int i = 0 ; i < traceLength; i++) points.append(QPointF(sample2ns * i , ts.analog_probes[j][i]));
    dataTrace[j]->replace(points);
  }
  for( int j = 0; j < 4; j++) {
    QVector<QPointF> points;
    for( unsigned int i = 0 ; i < traceLength; i++) points.append(QPointF(sample2ns * i , (j+1)*5000 + 4000*ts.digital_probes[j][i]));
    dataTrace[j+2]->replace(points);
  }

  plot->axes(Qt::Horizontal).first()->setRange(0, sample2ns * traceLength);
}

/// Re-range the browser spin box from the current board's ring buffer and draw the latest trace.
/// Only ever reached with the scope stopped, see ScopeControlOnOff().
void Scope::RefreshTraceBrowser(){

  if( !sbTraceIdx ) return; // called from ChangeDigitizer() before the widget exists

  int iDigi = cbScopeDigi->currentIndex();
  if( iDigi < 0 || !digiManager ){
    sbTraceIdx->setEnabled(false);
    return;
  }

  auto & traceRing = digiManager->GetTraceRingBuffer(iDigi);
  unsigned long nWritten = traceRing.index();
  unsigned long nAvail   = qMin(nWritten, (unsigned long) traceRing.size());

  /// block signals so re-ranging does not fire DrawTraceFromBuffer() mid-setup
  sbTraceIdx->blockSignals(true);
  if( nAvail == 0 ){
    sbTraceIdx->setRange(0, 0);
    sbTraceIdx->setSuffix("  (empty)");
    sbTraceIdx->setEnabled(false);
  }else{
    sbTraceIdx->setRange(0, nAvail - 1);
    sbTraceIdx->setValue(0);
    sbTraceIdx->setSuffix(" / " + QString::number(nAvail - 1));
    sbTraceIdx->setEnabled(true);
  }
  sbTraceIdx->blockSignals(false);

  if( nAvail > 0 ) DrawTraceFromBuffer(0);
}

/// Draw the backIdx-th newest trace held in the ring buffer; 0 is the latest.
/// Copies the slot and lap-checks it exactly like UpdateScope(). In standalone mode the producer is
/// provably stopped by now (DigiManager::StopACQ() joins the read thread), but in broker mode the
/// BrokerClient subscription thread owns this ring and keeps running after the ACQ stops, so the
/// check is what makes the browser safe in both modes. It costs one copy per spin box step.
void Scope::DrawTraceFromBuffer(int backIdx){

  if( !sbTraceIdx ) return;

  int iDigi = cbScopeDigi->currentIndex();
  if( iDigi < 0 || !digiManager ) return;

  auto & traceRing = digiManager->GetTraceRingBuffer(iDigi);

  unsigned long nWritten = traceRing.index();
  if( nWritten == 0 ) return;

  unsigned long nAvail = qMin(nWritten, (unsigned long) traceRing.size());
  if( backIdx < 0 || (unsigned long) backIdx >= nAvail ) return;

  const unsigned long slot = nWritten - 1 - backIdx;
  const TraceSnapshot ts = traceRing.ref(slot);
  if( traceRing.index() - slot >= traceRing.size() ) return; // lapped mid-copy, drop the frame

  unsigned int traceLength = qMin((unsigned int) ts.traceLenght, (unsigned int) MaxDisplayTraceDataLength);
  int sample2ns = PHA::TraceStep * (1 << cbWaveRes->currentIndex());

  PlotSnapshot(ts, traceLength, sample2ns);
}

void Scope::ProbeChange(RComboBox * cb[], const int size ){

  if( allowChange == false ) return;

  //printf("%s\n", __func__);
  QStandardItemModel * model[size] = {NULL};
  for( int i = 0; i < size; i++){
    model[i] = qobject_cast<QStandardItemModel*>(cb[i]->model());
    /// A combo that is not backed by a QStandardItemModel cannot have its items enabled or
    /// disabled at all, so there is nothing to do rather than a null to dereference.
    if( model[i] == NULL ) return;
  }

  /// Enable all items
  for( int i = 0; i < cb[0]->count(); i++) {
    for( int j = 0; j < size; j ++ ) {
      QStandardItem * item = model[j]->item(i);
      if( item ) item->setEnabled(true);   // combos need not be the same length
    }
  }

  for( int i = 0; i < size; i++){
    int index = cb[i]->currentIndex();
    if( index < 0 ) continue;              // empty combo: item(-1) is null
    for( int j = 0; j < size; j++){
      if( i == j ) continue;
      QStandardItem * item = model[j]->item(index);
      if( item ) item->setEnabled(false);
    }
  }

  //int ID = cbScopeDigi->currentIndex();
  if( size == 2) {// analog probes
    for( int j = 0; j < 2; j++ )dataTrace[j]->setName(cb[j]->currentText());
  }
  if( size == 4){ // digitial probes
    for( int j = 2; j < 6; j++ )dataTrace[j]->setName(cb[j-2]->currentText());
  }

}

void Scope::ScopeControlOnOff(bool on){

  bnScopeStop->setEnabled(!on);
  bnScopeStart->setEnabled(on);
  bnScopeReset->setEnabled(on);
  bnScopeReadSettings->setEnabled(on);

  /// the trace browser only makes sense with the scope stopped, so it follows the same enable state
  /// as the rest of the controls. on == true means "scope is stopped, settings may be changed".
  if( sbTraceIdx ){
    if( on ){
      RefreshTraceBrowser();
    }else{
      sbTraceIdx->setEnabled(false);
    }
  }

  if( digiManager->GetFPGAType(cbScopeDigi->currentIndex()) == DPPType::PHA ){
    sbRL->setEnabled(on);
    sbPT->setEnabled(on);
    sbTimeRiseTime->setEnabled(on);
    sbTimeGuard->setEnabled(on);
    sbTrapRiseTime->setEnabled(on);
    sbTrapFlatTop->setEnabled(on);
    sbTrapPoleZero->setEnabled(on);
    sbEnergyFineGain->setEnabled(on);
    sbTrapPeaking->setEnabled(on);
    cbPolarity->setEnabled(on);
    cbWaveRes->setEnabled(on);
    cbTrapPeakAvg->setEnabled(on);
    cbBaselineAvg->setEnabled(on);

    //sbDCOffset->setEnabled(on);
    //sbThreshold->setEnabled(on);
    //sbBaselineGuard->setEnabled(on);
    //sbPileUpGuard->setEnabled(on);
    //cbLowFreqFilter->setEnabled(on);
  }

  if( digiManager->GetFPGAType(cbScopeDigi->currentIndex()) == DPPType::PSD ){

    cbPolarity->setEnabled(on);
    cbWaveRes->setEnabled(on);
    cbbADCInputBaselineAvg->setEnabled(on);
    cbbSmoothingFactor->setEnabled(on);
    cbbTriggerFilter->setEnabled(on);
    cbbTimeFilterSmoothing->setEnabled(on);
    cbbEnergyGain->setEnabled(on);

    sbRL->setEnabled(on);
    sbPT->setEnabled(on);
    
    //sbThreshold->setEnabled(on);
    //sbDCOffset->setEnabled(on);
    
    //spbADCInputBaselineGuard->setEnabled(on);
    //spbCFDDelay->setEnabled(on);
    //spbCFDFraction->setEnabled(on);
    //spbAbsBaseline->setEnabled(on);
    //spbTimeFilterReTriggerGuard->setEnabled(on);
    //spbPileupGap->setEnabled(on);
    //spbGateLong->setEnabled(on);
    //spbGateShort->setEnabled(on);
    //spbGateOffset->setEnabled(on);

  }

}

void Scope::ScopeReadSpinBoxValue(int iDigi, int ch, RSpinBox *sb, const Reg digPara){
  std::string ans = digiManager->ReadValueFromCache(iDigi, digPara, ch);
  sb->setValue(atoi(ans.c_str()));
}

void Scope::ScopeReadComboBoxValue(int iDigi, int ch, RComboBox *cb, const Reg digPara){
  std::string ans = digiManager->ReadValueFromCache(iDigi, digPara, ch);
  int index = cb->findData(QString::fromStdString(ans));
  if( index >= 0 && index < cb->count()) {
    cb->setCurrentIndex(index);
  }else{
    qDebug() << QString::fromStdString(ans);
  }
}

void Scope::ScopeMakeSpinBox(RSpinBox * &sb, QString str, QGridLayout *layout, int row, int col, const Reg digPara){
  //printf("%s\n", __func__);
  QLabel * lb = new QLabel(str, settingBox);
  lb->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lb, row, col);
  sb = new RSpinBox(settingBox);
  sb->setMinimum(atof(digPara.GetAnswers()[0].first.c_str()));
  sb->setMaximum(atof(digPara.GetAnswers()[1].first.c_str()));
  sb->setSingleStep(atof(digPara.GetAnswers()[2].first.c_str()));
  layout->addWidget(sb, row, col+1);
  connect(sb, &RSpinBox::valueChanged, this, [=](){
    if( !allowChange ) return;
    sb->setStyleSheet("color:blue");
  });
  connect(sb, &RSpinBox::returnPressed, this, [=](){
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    if( sb->decimals() == 0 && sb->singleStep() != 1) {
      double step = sb->singleStep();
      double value = sb->value();
      sb->setValue( (std::round(value/step)*step));
    }

    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    QString msg;
    msg = QString::fromStdString(digPara.GetPara()) + "|DIG:"+ QString::number(digiManager->GetSerialNumber(iDigi)) + ",CH:" + (ch == -1 ? "All" : QString::number(ch));
    msg += " = " + QString::number(sb->value());
    if( digiManager->WriteValue(iDigi, digPara, std::to_string((int)sb->value()), ch)){
      SendLogMsg(msg + "|OK.");
      sb->setStyleSheet("");
      UpdateSettingsFromMemeory();
      UpdateOtherPanels();
    }else{
      SendLogMsg(msg + "|Fail.");
      sb->setStyleSheet("color:red;");
    }
  });


}

void Scope::ScopeMakeComoBox(RComboBox * &cb, QString str, QGridLayout *layout, int row, int col, const Reg digPara){
  QLabel * lb = new QLabel(str, settingBox);
  lb->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lb, row, col);

  cb = new RComboBox(settingBox);
  for( int i = 0 ; i < (int) digPara.GetAnswers().size(); i++){
    cb->addItem(QString::fromStdString((digPara.GetAnswers())[i].second), QString::fromStdString((digPara.GetAnswers())[i].first));
  }
  layout->addWidget(cb, row, col+1);

  connect(cb, &RComboBox::currentIndexChanged, this, [=](){
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    QString msg;
    msg = QString::fromStdString(digPara.GetPara()) + "|DIG:"+ QString::number(digiManager->GetSerialNumber(iDigi)) + ",CH:" + (ch == -1 ? "All" : QString::number(ch));
    msg += " = " + cb->currentData().toString();
    if( digiManager->WriteValue(iDigi, digPara, cb->currentData().toString().toStdString(), ch)){
      SendLogMsg(msg + "|OK.");
      cb->setStyleSheet("");
      UpdateSettingsFromMemeory();
      UpdateOtherPanels();
    }else{
      SendLogMsg(msg + "|Fail.");
      cb->setStyleSheet("color:red;");
    }
  });
}



