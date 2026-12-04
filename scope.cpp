#include "scope.h"

#include <QValueAxis>
#include <QRandomGenerator>
#include <QGroupBox>
#include <QStandardItemModel>
#include <QLabel>
#include <QHBoxLayout>

#include <vector>

#define MaxDisplayTraceDataLength 2000 //data point, 
#define MiniTraceUpdateTimeSec 0.1

Scope::Scope(Digitizer2Gen **digi, unsigned int nDigi, ReadDataThread ** readDataThread, QMainWindow *parent) : QMainWindow(parent){
  this->digi = digi;
  this->nDigi = nDigi;
  if( nDigi > MaxNumberOfDigitizer ) {
    this->nDigi = MaxNumberOfDigitizer;
    qDebug() << "Please increase the MaxNumberOfChannel";
  }
  this->readDataThread = readDataThread;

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
    cbScopeDigi->addItem("Digi-" + QString::number(digi[i]->GetSerialNumber()), i);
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
    Digitizer2Gen::ChangeGroup group(digi[iDigi], "Scope : change to ch-" + std::to_string(ch));
    RestoreSettings(false);
    if( digi[iDigi]->IsAcqOn()){
      digi[iDigi]->WriteValue(PHA::CH::ChannelEnable, "False", prevCh);
      digi[iDigi]->WriteValue(PHA::CH::ChannelEnable, "True", ch);
      digi[iDigi]->WriteValue(PHA::CH::WaveSaving, "Always", ch);
      digi[iDigi]->WriteValue(PHA::CH::WaveTriggerSource, "ChSelfTrigger", ch);
    }

  });

  bnScopeReset = new QPushButton("ReProgram Channels", this);
  layout->addWidget(bnScopeReset, rowID, 2);
  connect(bnScopeReset, &QPushButton::clicked, this, [=](){
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    if( iDigi < 0 || !digi || !digi[iDigi] ) return;
    //digi[iDigi]->Reset();
    Digitizer2Gen::ChangeGroup group(digi[iDigi], "Scope : re-program channels to default");   // memory is re-read below
    digi[iDigi]->ProgramChannels();

    /// ProgramChannels() writes through the raw-string WriteValue(const char *, ...) overload,
    /// which does NOT update the in-memory settings cache -- only the Reg overload does. Without
    /// this re-read the cache still holds the pre-reprogram values, and everything downstream
    /// believes them: ReadScopeSettings() below only reads memory, the panels this notifies read
    /// memory, and worst of all StartACQ()'s per-run SaveSettingsToFile() would record the OLD
    /// configuration next to the raw data while the board ran the new one.
    /// DigiSettingsPanel::SetDefaultPHASettigns() already does this via RefreshSettings().
    digi[iDigi]->ReadAllSettings();

    //SendLogMsg("Reset Digi-" + QString::number(digi[iDigi]->GetSerialNumber()) + " and Set Default PHA.");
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
    digi[iDigi]->WriteValue(anaProbeList[0], (cbAnaProbe[0]->currentData()).toString().toStdString(), ch);
  });
  
  connect(cbAnaProbe[1], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digi[iDigi]->WriteValue(anaProbeList[1], (cbAnaProbe[1]->currentData()).toString().toStdString(), ch);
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
    digi[iDigi]->WriteValue(digiProbeList[0], (cbDigProbe[0]->currentData()).toString().toStdString(), ch);
  });
  connect(cbDigProbe[1], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digi[iDigi]->WriteValue(digiProbeList[1], (cbDigProbe[1]->currentData()).toString().toStdString(), ch);
  });
  connect(cbDigProbe[2], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digi[iDigi]->WriteValue(digiProbeList[2], (cbDigProbe[2]->currentData()).toString().toStdString(), ch);
  });
  connect(cbDigProbe[3], &RComboBox::currentIndexChanged, this, [=](){ 
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    digi[iDigi]->WriteValue(digiProbeList[3], (cbDigProbe[3]->currentData()).toString().toStdString(), ch);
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

    if( digi[0]->GetFPGAType() == DPPType::PHA ) SetupPHA();
    
    if( digi[0]->GetFPGAType() == DPPType::PSD ) SetupPSD();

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

  //------------ accepted rate, under the trigger rate
  rowID ++;
  QLabel * lbAcceptedRate = new QLabel("Accepted Rate [Hz] : ", this);
  lbAcceptedRate->setAlignment(Qt::AlignCenter | Qt::AlignRight);
  layout->addWidget(lbAcceptedRate, rowID, 2);

  leAcceptedRate = new QLineEdit(this);
  leAcceptedRate->setAlignment(Qt::AlignRight);
  leAcceptedRate->setReadOnly(true);
  layout->addWidget(leAcceptedRate, rowID, 3);

  show();

  //StartScope();

  UpdateSettingsFromMemeory();

  oldDigi = cbScopeDigi->currentIndex();
  oldCh = cbScopeCh->currentIndex();;
  waveSaving = digi[oldDigi]->ReadValue(PHA::CH::WaveSaving, oldCh);
  waveTriggerSource = digi[oldDigi]->ReadValue(PHA::CH::WaveTriggerSource, oldCh);
  clockSource = digi[oldDigi]->ReadValue(PHA::DIG::ClockSource);
  startSource = digi[oldDigi]->ReadValue(PHA::DIG::StartSource);
  syncOutMode = digi[oldDigi]->ReadValue(PHA::DIG::SyncOutMode);

  for( int ch2 = 0 ; ch2 < digi[oldDigi]->GetNChannels(); ch2 ++){
    channelEnable[oldDigi][ch2] = digi[oldDigi]->ReadValue(PHA::CH::ChannelEnable, ch2);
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
  for( int i = 0; i < digi[index]->GetNChannels(); i++){
    cbScopeCh->addItem("ch-" + QString::number(i), i);
  }
  cbScopeCh->setCurrentIndex(0);

  anaProbeList.clear();
  digiProbeList.clear();
  if( digi[index]->GetFPGAType() == DPPType::PHA ) {
    anaProbeList.push_back(PHA::CH::WaveAnalogProbe0);
    anaProbeList.push_back(PHA::CH::WaveAnalogProbe1);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe0);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe1);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe2);
    digiProbeList.push_back(PHA::CH::WaveDigitalProbe3);
  } 
  if( digi[index]->GetFPGAType() == DPPType::PSD){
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

  if( digi[index]->GetFPGAType() == DPPType::PHA ) SetupPHA();

  if( digi[index]->GetFPGAType() == DPPType::PSD ) SetupPSD();


  ReadScopeSettings();

  if( digi[index]->IsAcqOn() ){
    Digitizer2Gen::ChangeGroup group(digi[index], "Scope : change to this board");
    digi[index]->WriteValue(PHA::CH::ChannelEnable, "False", -1);
    digi[index]->WriteValue(PHA::CH::ChannelEnable, "True", cbScopeCh->currentIndex());
  }
  allowChange = true;

  /// SetupPHA/SetupPSD just rebuilt every setting widget, enabled. While the scope runs that
  /// handed the user Polarity and the filter times, which the board refuses mid-acquisition --
  /// the "polarity turns red and cannot change back" report. Put the running-state lock back.
  if( scopeRunning ) ScopeControlOnOff(false);

  RefreshTraceBrowser(); // this board has its own ring buffer
}

void Scope::CleanUpSettingsGroupBox(){
  scopeCtrls.clear();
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
  if( !digi[iDigi] || digi[iDigi]->IsDummy() || !digi[iDigi]->IsConnected()) return;

  UpdateSettingsFromMemeory();

}

void Scope::UpdateSettingsFromMemeory(){
  if( !isVisible() ) return;

  printf("Scope::%s\n", __func__);

  int iDigi = cbScopeDigi->currentIndex();
  if( !digi[iDigi] || digi[iDigi]->IsDummy() || !digi[iDigi]->IsConnected()) return;

  allowChange = false;

  int ch = cbScopeCh->currentIndex();

  for( int i = 0 ; i < 2; i++){
    if( digi[iDigi]->GetFPGAType() == DPPType::PHA ) ScopeReadComboBoxValue(iDigi, ch, cbAnaProbe[i], PHA::CH::AnalogProbe[i]);
    if( digi[iDigi]->GetFPGAType() == DPPType::PSD ) ScopeReadComboBoxValue(iDigi, ch, cbAnaProbe[i], PSD::CH::AnalogProbe[i]);
  }

  for( int i = 0 ; i < 4; i++){
    if( digi[iDigi]->GetFPGAType() == DPPType::PHA )  ScopeReadComboBoxValue(iDigi, ch, cbDigProbe[i], PHA::CH::DigitalProbe[i]);
    if( digi[iDigi]->GetFPGAType() == DPPType::PSD )  ScopeReadComboBoxValue(iDigi, ch, cbDigProbe[i], PSD::CH::DigitalProbe[i]);
  }

  if(  digi[iDigi]->GetFPGAType() == DPPType::PHA ){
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

    cbPolarity->setStyleSheet("");
    cbWaveRes->setStyleSheet("");
    cbTrapPeakAvg->setStyleSheet("");
    cbBaselineAvg->setStyleSheet("");
    cbLowFreqFilter->setStyleSheet("");

    sbRL->setStyleSheet("");
    sbPT->setStyleSheet("");
    sbDCOffset->setStyleSheet("");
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

  if(  digi[iDigi]->GetFPGAType() == DPPType::PSD ){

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
    digi[oldDigi]->WriteValue(PHA::DIG::ClockSource, clockSource);
    digi[oldDigi]->WriteValue(PHA::DIG::StartSource, startSource);
    digi[oldDigi]->WriteValue(PHA::DIG::SyncOutMode, syncOutMode);
  }
  digi[oldDigi]->WriteValue(PHA::CH::WaveSaving, waveSaving, oldCh);
  digi[oldDigi]->WriteValue(PHA::CH::WaveTriggerSource, waveTriggerSource, oldCh);

  // back up data for new digi and ch
  int iDigi = cbScopeDigi->currentIndex();
  int ch = cbScopeCh->currentIndex();

  waveSaving = digi[iDigi]->GetSettingValueFromMemory(PHA::CH::WaveSaving, ch);
  waveTriggerSource = digi[iDigi]->GetSettingValueFromMemory(PHA::CH::WaveTriggerSource, ch);
  if( changeBoard ){
    clockSource = digi[iDigi]->GetSettingValueFromMemory(PHA::DIG::ClockSource);
    startSource = digi[iDigi]->GetSettingValueFromMemory(PHA::DIG::StartSource);
    syncOutMode = digi[iDigi]->GetSettingValueFromMemory(PHA::DIG::SyncOutMode);
  }
  oldDigi = iDigi;
  oldCh = ch;
}

void Scope::StartScope(){

  if( !digi ) return;

  /// Reads the board named by cbScopeDigi, not any loop variable, so once is enough.
  ReadScopeSettings();

  bool anyStarted = false;

  for( int iDigi = 0 ; iDigi < nDigi; iDigi ++ ){

    /// continue, not return: a dummy at index 0 would otherwise abandon the whole loop and
    /// StartScope() would silently do nothing for every real board after it.
    if( digi[iDigi]->IsDummy() ) continue;

    int ch = cbScopeCh->currentIndex();

    //*---- set digitizer to take full trace; since in scope mode, no data saving, speed would be fast (How fast?)
    //* when the input rate is faster than trigger rate, Digitizer will stop data taking.

    { /// the scope's temporary settings, logged together (before the start); StopScope puts them back
      Digitizer2Gen::ChangeGroup group(digi[iDigi], "Scope start (temporary settings, restored at stop)");

      /// the settings are the same for PHA and PSD
      for( int ch2 = 0 ; ch2 < digi[iDigi]->GetNChannels(); ch2 ++){
        channelEnable[iDigi][ch2] = digi[iDigi]->ReadValue(PHA::CH::ChannelEnable, ch2);
      }
      digi[iDigi]->WriteValue(PHA::CH::ChannelEnable, "False", -1);

      if( iDigi == cbScopeDigi->currentIndex() ){
        clockSource = digi[iDigi]->ReadValue(PHA::DIG::ClockSource);
        startSource = digi[iDigi]->ReadValue(PHA::DIG::StartSource);
        syncOutMode = digi[iDigi]->ReadValue(PHA::DIG::SyncOutMode);
        waveSaving =  digi[iDigi]->ReadValue(PHA::CH::WaveSaving, ch);
        waveTriggerSource = digi[iDigi]->ReadValue(PHA::CH::WaveTriggerSource, ch);
        oldDigi = iDigi;
        oldCh = ch;

        digi[iDigi]->WriteValue(PHA::CH::ChannelEnable, "True", ch);
        digi[iDigi]->WriteValue(PHA::CH::WaveSaving, "Always", ch);
        digi[iDigi]->WriteValue(PHA::CH::WaveTriggerSource, "ChSelfTrigger", ch);

        digi[iDigi]->WriteValue(PHA::DIG::ClockSource, "Internal");
        digi[iDigi]->WriteValue(PHA::DIG::StartSource, "SWcmd");
        digi[iDigi]->WriteValue(PHA::DIG::SyncOutMode, "Disabled");

      }

      /// the statistics count during scope runs too (the scalar runs alongside); see EnsureStatEvents
      const QString statMsg = StatEventsMessage(digi[iDigi]->EnsureStatEvents());
      if( !statMsg.isEmpty() ) SendLogMsg("Digi-" + QString::number(digi[iDigi]->GetSerialNumber()) + " : " + statMsg);
    }

    digi[iDigi]->SetDataFormat(DataFormat::ALL);

    /// drop the previous run's traces so the browser only ever shows this run. Safe here: this
    /// board's ReadDataThread is started below, so nothing is writing to its ring yet.
    digi[iDigi]->traceRingBuffer.clear();
    digi[iDigi]->fillTraceRing.store(true, std::memory_order_relaxed);
    accTimer.invalidate();   // new run: restart the accepted-rate window

    digi[iDigi]->StartACQ();

    readDataThread[iDigi]->SetSaveData(false);
    readDataThread[iDigi]->start(QThread::HighestPriority);

    anyStarted = true;
  }

  /// One trace thread and one control state for the whole scope, not one per board. Restarting an
  /// already-running QThread once per digitizer was the visible part of having these inside.
  if( anyStarted ){
    updateTraceThread->start();
    scopeRunning = true;
    ScopeControlOnOff(false);
    emit TellSettingsPanelControlOnOff();
  }

  emit TellACQOnOff(true);
  allowChange = true;
}

void Scope::StopScope(){

  /// Only a running scope has anything to stop and restore. The window's close button and the
  /// destructor call this too; without the guard they wrote the backup from the last scope start
  /// back to the board -- e.g. WaveSaving of the scope channel, long after the user changed it.
  if( !scopeRunning ) return;

  printf("%s\n", __func__);

  updateTraceThread->Stop();
  updateTraceThread->wait();

  /// the settings are the same for PHA and PSD

  if(digi){
    for(int i = 0; i < nDigi; i++){
      if( digi[i]->IsDummy() ) continue;

      readDataThread[i]->Stop();
      readDataThread[i]->wait();
      /// After the join, so the ring keeps this run's last traces for the trace browser.
      digi[i]->fillTraceRing.store(false, std::memory_order_relaxed);

      digi[i]->StopACQ();
      Digitizer2Gen::ChangeGroup group(digi[i], "Scope stop (settings restored)");
      for( int ch2 = 0 ; ch2 < digi[i]->GetNChannels(); ch2 ++){
        digi[i]->WriteValue(PHA::CH::ChannelEnable, channelEnable[i][ch2], ch2);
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
  /// An empty or not-yet-populated combo gives currentIndex() == -1. digi[-1] is an out-of-bounds
  /// read and 1 << -1 is undefined, so every site that shifts by the wave-resolution index has to
  /// clamp it first.
  int sample2ns = PHA::TraceStep * (1 << (waveRes < 0 ? 0 : waveRes));

  if( iDigi < 0 || ch < 0 || !digi || !digi[iDigi] ) return;

  /// the settings are the same for PHA and PSD

  {

    /// Accepted rate: hits ReadData() delivered on this channel (GetAcceptedCount, the scalar's
    /// "Accepted" column) over host time. Averaged over >= 1 s: this runs every 0.1 s, where a rate
    /// would jump by whole hits. A new board/channel or run restarts the window (shown blank meanwhile).
    /// The trigger rate (a blocking board read) is refreshed at the same moments, not every tick.
    const uint64_t acc = digi[iDigi]->GetAcceptedCount(ch);
    bool readTrig = false;
    if( iDigi != accDigi || ch != accCh || !accTimer.isValid() || acc < accCount0 ){
      accDigi = iDigi; accCh = ch; accCount0 = acc;
      accTimer.start();
      leAcceptedRate->clear();
      readTrig = true;
    }else if( accTimer.elapsed() >= 1000 ){
      const double hz = (acc - accCount0) * 1000.0 / accTimer.elapsed();
      leAcceptedRate->setText(QString::number(hz, 'f', 1));
      accCount0 = acc;
      accTimer.restart();
      readTrig = true;
    }
    if( readTrig ){
      const std::string haha = digi[iDigi]->ReadValue(PHA::CH::SelfTrgRate, ch);
      leTriggerRate->setText(QString::fromStdString(haha));
      lastTrigRate = atoi(haha.c_str());
    }

    /// Take a private copy of the newest completed snapshot, slot (traceIdx - 1). The DAQ thread can
    /// lap us mid-copy, so re-read the write cursor afterwards and drop the frame if it reached our
    /// slot again. The check is entirely on this side - the producer pays nothing for it.
    /// Only the samples that will be drawn are copied (at most MaxDisplayTraceDataLength), not the
    /// whole snapshot.
    TraceSnapshot & ts = scopeTs;
    unsigned int traceLength = 0;
    bool traceValid = false;

    unsigned long traceIdx = digi[iDigi]->traceRingBuffer.index();
    if( traceIdx > 0 ){
      const TraceSnapshot & src = digi[iDigi]->traceRingBuffer.ref(traceIdx - 1);
      const unsigned int n = qMin((unsigned int) src.traceLenght, (unsigned int) MaxDisplayTraceDataLength);
      ts.traceLenght = n;
      for( int j = 0; j < 2; j++ ) memcpy(ts.analog_probes[j],  src.analog_probes[j],  n * sizeof(int32_t));
      for( int j = 0; j < 4; j++ ) memcpy(ts.digital_probes[j], src.digital_probes[j], n);
      if( digi[iDigi]->traceRingBuffer.index() - (traceIdx - 1) < digi[iDigi]->traceRingBuffer.size() ){
        traceValid = true;
        traceLength = n;
      }
    }

    if( lastTrigRate == 0 || !traceValid ) {
      for( int j = 0; j < 6; j++){
        QVector<QPointF> points;
        points.reserve(traceLength);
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
    points.reserve(traceLength);
    for( unsigned int i = 0 ; i < traceLength; i++) points.append(QPointF(sample2ns * i , ts.analog_probes[j][i]));
    dataTrace[j]->replace(points);
  }
  for( int j = 0; j < 4; j++) {
    QVector<QPointF> points;
    points.reserve(traceLength);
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
  if( iDigi < 0 || !digi || !digi[iDigi] ){
    sbTraceIdx->setEnabled(false);
    return;
  }

  unsigned long nWritten = digi[iDigi]->traceRingBuffer.index();
  unsigned long nAvail   = qMin(nWritten, (unsigned long) digi[iDigi]->traceRingBuffer.size());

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
/// No lap check and no copy is needed here, unlike UpdateScope(): this is only reachable when the
/// scope is stopped, so ReadDataThread has been joined and the ring is static.
void Scope::DrawTraceFromBuffer(int backIdx){

  if( !sbTraceIdx ) return;

  int iDigi = cbScopeDigi->currentIndex();
  if( iDigi < 0 || !digi || !digi[iDigi] ) return;

  unsigned long nWritten = digi[iDigi]->traceRingBuffer.index();
  if( nWritten == 0 ) return;

  unsigned long nAvail = qMin(nWritten, (unsigned long) digi[iDigi]->traceRingBuffer.size());
  if( backIdx < 0 || (unsigned long) backIdx >= nAvail ) return;

  const TraceSnapshot & ts = digi[iDigi]->traceRingBuffer.ref(nWritten - 1 - backIdx);
  unsigned int traceLength = qMin((unsigned int) ts.traceLenght, (unsigned int) MaxDisplayTraceDataLength);
  const int waveRes = cbWaveRes->currentIndex();
  int sample2ns = PHA::TraceStep * (1 << (waveRes < 0 ? 0 : waveRes));

  PlotSnapshot(ts, traceLength, sample2ns);
}

void Scope::ProbeChange(RComboBox * cb[], const int size ){

  if( allowChange == false ) return;

  //printf("%s\n", __func__);
  /// Not QStandardItemModel * model[size]: size is a run-time argument, so that is a VLA, and a
  /// VLA with an initialiser at that -- two GCC extensions, neither of them standard C++.
  std::vector<QStandardItemModel *> model(size, nullptr);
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

  /// the trace browser reads the ring without any lap check, so it may only be used while the
  /// producer is stopped. StopScope() calls us after readDataThread[i]->wait(), so by now the
  /// DAQ threads are joined and the ring is static.
  if( sbTraceIdx ){
    if( on ){
      RefreshTraceBrowser();
    }else{
      sbTraceIdx->setEnabled(false);
    }
  }

  //^======== Which settings stay editable while the scope is running -- edit this block.
  /// `on` is true when the scope is stopped. setEnabled(true) = live while the scope runs;
  /// setEnabled(on) = locked while it runs. The loop below also locks anything the board itself
  /// refuses while acquiring (Digitizer2Gen::IsSetInRun), whatever this block says, so a wrong
  /// `true` here only greys out instead of failing in red.
  const int iDigi = cbScopeDigi->currentIndex();

  if( digi[iDigi]->GetFPGAType() == DPPType::PHA ){
    //--- live
    sbThreshold->setEnabled(true);
    sbDCOffset->setEnabled(true);
    sbPT->setEnabled(true);
    sbBaselineGuard->setEnabled(true);
    sbPileUpGuard->setEnabled(true);
    cbLowFreqFilter->setEnabled(true);
    //--- locked while running (the board refuses these during acquisition)
    sbRL->setEnabled(on);
    cbPolarity->setEnabled(on);
    cbWaveRes->setEnabled(on);
    sbTimeRiseTime->setEnabled(on);
    sbTimeGuard->setEnabled(on);
    sbTrapRiseTime->setEnabled(on);
    sbTrapFlatTop->setEnabled(on);
    sbTrapPoleZero->setEnabled(on);
    sbEnergyFineGain->setEnabled(on);
    sbTrapPeaking->setEnabled(on);
    cbTrapPeakAvg->setEnabled(on);
    cbBaselineAvg->setEnabled(on);
  }

  if( digi[iDigi]->GetFPGAType() == DPPType::PSD ){
    //--- live
    sbThreshold->setEnabled(true);
    sbDCOffset->setEnabled(true);
    sbPT->setEnabled(true);
    spbADCInputBaselineGuard->setEnabled(true);
    spbAbsBaseline->setEnabled(true);
    spbPileupGap->setEnabled(true);
    //--- locked while running
    cbbSmoothingFactor->setEnabled(on);      // settable in run, kept locked by choice
    cbbTimeFilterSmoothing->setEnabled(on);  // settable in run, kept locked by choice
    sbRL->setEnabled(on);
    cbPolarity->setEnabled(on);
    cbWaveRes->setEnabled(on);
    cbbADCInputBaselineAvg->setEnabled(on);
    cbbTriggerFilter->setEnabled(on);
    cbbEnergyGain->setEnabled(on);
    spbCFDDelay->setEnabled(on);
    spbCFDFraction->setEnabled(on);
    spbTimeFilterReTriggerGuard->setEnabled(on);
    spbGateLong->setEnabled(on);
    spbGateShort->setEnabled(on);
    spbGateOffset->setEnabled(on);
  }

  if( !on ){
    for( const auto & c : scopeCtrls ){
      if( !digi[iDigi]->IsSetInRun(c.second) ) c.first->setEnabled(false);
    }
  }
}

void Scope::ScopeReadSpinBoxValue(int iDigi, int ch, RSpinBox *sb, const Reg digPara){
  std::string ans = digi[iDigi]->GetSettingValueFromMemory(digPara, ch);
  sb->setValue(atof(ans.c_str())); // atof: Fine Gain 1.234 showed as 1
}

void Scope::ScopeReadComboBoxValue(int iDigi, int ch, RComboBox *cb, const Reg digPara){
  std::string ans = digi[iDigi]->GetSettingValueFromMemory(digPara, ch);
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
  scopeCtrls.push_back({sb, digPara});
  /// Decimals before the range (QDoubleSpinBox rounds min/max to them): Fine Gain's step is 0.001.
  if( digPara.GetAnswerType() == ANSTYPE::FLOAT ) sb->SetDecimalsFromStep(digPara.GetAnswers()[2].first);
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
    if( digi[iDigi]->WriteValue(digPara, sb->ValueString(), ch)){
      sb->setStyleSheet("");
      UpdateSettingsFromMemeory();
      UpdateOtherPanels();
    }else{
      ReportWriteFail(sb);
    }
  });


}

void Scope::ScopeMakeComoBox(RComboBox * &cb, QString str, QGridLayout *layout, int row, int col, const Reg digPara){
  QLabel * lb = new QLabel(str, settingBox);
  lb->setAlignment(Qt::AlignRight | Qt::AlignCenter);
  layout->addWidget(lb, row, col);

  cb = new RComboBox(settingBox);
  scopeCtrls.push_back({cb, digPara});
  for( int i = 0 ; i < (int) digPara.GetAnswers().size(); i++){
    cb->addItem(QString::fromStdString((digPara.GetAnswers())[i].second), QString::fromStdString((digPara.GetAnswers())[i].first));
  }
  layout->addWidget(cb, row, col+1);

  connect(cb, &RComboBox::currentIndexChanged, this, [=](){
    if( !allowChange ) return;
    int iDigi = cbScopeDigi->currentIndex();
    int ch = cbScopeCh->currentIndex();
    if( chkSetAllChannel->isChecked() ) ch = -1;
    if( digi[iDigi]->WriteValue(digPara, cb->currentData().toString().toStdString(), ch)){
      cb->setStyleSheet("");
      UpdateSettingsFromMemeory();
      UpdateOtherPanels();
    }else{
      ReportWriteFail(cb);
    }
  });
}

/// A failed write leaves the board unchanged, so refill the widgets from the cache (what the
/// board reported) rather than leave the rejected value on show, then mark this one red (the change
/// log has already said why).
void Scope::ReportWriteFail(QWidget * w){
  UpdateSettingsFromMemeory();
  w->setStyleSheet("color:red;");
}



