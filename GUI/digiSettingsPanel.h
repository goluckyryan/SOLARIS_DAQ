#ifndef DigiSettings_H
#define DigiSettings_H

#include <QWidget>
#include <QLineEdit>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QScrollArea>
#include <QTabWidget>
#include <QGroupBox>
#include <QRadioButton>
#include <QCheckBox>
#include <QComboBox>
#include <QTableWidget>
#include <QDebug>
#include <QPushButton>
#include <QFrame>
#include <QSignalMapper>
#include <QHash>

#include "ClassDigitizer2Gen.h"
#include "DigiManager.h"
#include "CustomWidgets.h"
#include "macro.h"

//^#######################################################
class DigiSettingsPanel : public QWidget{
  Q_OBJECT

public:
  DigiSettingsPanel(DigiManager * digiManager, unsigned short nDigi, QString analysisPath, QWidget * parent = nullptr);
  ~DigiSettingsPanel();

private slots:  
  void onTriggerClick(int haha);
  void ReadTriggerMap();

  void SaveSettings();
  void LoadSettings();
  void SetDefaultSettings();
  void RefreshSettings(); // this read digitizer and ShowSettingToPanel

public slots:
  void EnableControl();
  void UpdatePanelFromMemory(bool onlyStatus = false);
  void UpdateStatus();
  /// A parameter was written on the broker by another client; the local cache is already
  /// updated by the time this is called (GUI thread). Repaint the current tab from the cache
  /// so the change is visible immediately. Cheap: UpdatePanelFromMemory(false) is cache-only.
  void ParamChanged(int digi, const QString & path, const QString & value);

signals:

  void UpdateOtherPanels();
  void SendLogMsg(const QString &msg);

private:
  
  DigiManager * digiManager;
  unsigned short nDigi;
  unsigned short ID; // index for digitizer;

  QString digiSettingPath;

  QTabWidget * tabWidget;

  //------------ Layout/GroupBox
  QWidget * bdCfg[MaxNumberOfDigitizer];
  QWidget * bdTestPulse[MaxNumberOfDigitizer];
  QWidget * bdVGA[MaxNumberOfDigitizer];
  QWidget * bdLVDS[MaxNumberOfDigitizer];
  QWidget * bdITL[MaxNumberOfDigitizer];
  QWidget * bdGroup[MaxNumberOfDigitizer];


  QGroupBox * box0[MaxNumberOfDigitizer];
  QGroupBox * box1[MaxNumberOfDigitizer];
  QGroupBox * box3[MaxNumberOfDigitizer];
  QGroupBox * box4[MaxNumberOfDigitizer];
  QGroupBox * box5[MaxNumberOfDigitizer];
  QGroupBox * box6[MaxNumberOfDigitizer];

  QTabWidget * inputTab[MaxNumberOfDigitizer];
  QTabWidget * trapTab[MaxNumberOfDigitizer];
  QTabWidget * probeTab[MaxNumberOfDigitizer];
  QTabWidget * otherTab[MaxNumberOfDigitizer];
  QTabWidget * triggerTab[MaxNumberOfDigitizer];
  QTabWidget * triggerMapTab[MaxNumberOfDigitizer];

  QTabWidget * chTabWidget[MaxNumberOfDigitizer];
  QWidget * digiTab[MaxNumberOfDigitizer];

  bool enableSignalSlot;

  /// ---------------------------------------------------- which parameter a widget belongs to (master:3168f7c)
  /// Every widget the Setup* helpers build -- and every single-parameter tab page the tab helpers
  /// build -- records the Reg it edits. EnableControl() then locks each widget by that parameter's
  /// OWN board attribute (the setinrun flag, read at open) instead of by a hardcoded list of
  /// container names, which is what the previous version was: a list that drifted from what the
  /// board actually accepts mid-run, locking boxes the board would take and leaving editable ones
  /// it would refuse. Insert by POINTER; widgets live as long as the panel.
  QHash<QWidget *, Reg> ctrlReg;
  bool EditableNow(int id, QWidget * w) const;
  void LockChildren(int id, QWidget * container);
  /// A failed write leaves the board unchanged, so the widget must not keep showing what was typed:
  /// refill every widget from the cache (which holds what the board reported), then mark this one
  /// red (the change log has already said why). w may be null for a widget whose state IS its
  /// background colour -- the ITL connect buttons, the trigger map -- where the refill alone is the
  /// revert. master:7141f50.
  void ReportWriteFail(QWidget * w);

  //---------------- Inquiry and copy
  QTabWidget * ICTab; // inquiry and copy

  RComboBox * cbIQDigi;
  RComboBox * cbBdSettings;
  RComboBox * cbIQCh;
  RComboBox * cbChSettings;

  QGroupBox * icBox1;
  QGroupBox * icBox2;

  QLineEdit * leBdSettingsType;
  QLineEdit * leBdSettingsRead;
  QLineEdit * leBdSettingsUnit;
  RComboBox * cbBdAns;
  RSpinBox *  sbBdSettingsWrite;
  QLineEdit * leBdSettingsWrite;

  QLineEdit * leChSettingsType;
  QLineEdit * leChSettingsRead;
  QLineEdit * leChSettingsUnit;
  RComboBox * cbChSettingsWrite;
  RSpinBox *  sbChSettingsWrite;
  QLineEdit * leChSettingsWrite;

  RComboBox * cbCopyDigiFrom;
  RComboBox * cbCopyDigiTo;
  QRadioButton * rbCopyChFrom[MaxNumberOfChannel];
  QCheckBox * chkChTo[MaxNumberOfChannel];

  QPushButton * pbCopyChannel;
  QPushButton * pbCopyBoard;
  QPushButton * pbCopyDigi;
  
  //------------ status
  QLineEdit * leInfo[MaxNumberOfDigitizer][12];
  QPushButton * LEDStatus[MaxNumberOfDigitizer][19];
  QPushButton * ACQStatus[MaxNumberOfDigitizer][19];
  QLineEdit * leTemp[MaxNumberOfDigitizer][8];

  //------------- buttons
  QPushButton * bnReadSettngs[MaxNumberOfChannel];
  QPushButton * bnResetBd[MaxNumberOfChannel];
  QPushButton * bnDefaultSetting[MaxNumberOfChannel];
  QPushButton * bnSaveSettings[MaxNumberOfChannel];
  QPushButton * bnLoadSettings[MaxNumberOfChannel];
  QPushButton * bnClearData[MaxNumberOfChannel];
  QPushButton * bnArmACQ[MaxNumberOfChannel];
  QPushButton * bnDisarmACQ[MaxNumberOfChannel];
  QPushButton * bnSoftwareStart[MaxNumberOfChannel];
  QPushButton * bnSoftwareStop[MaxNumberOfChannel];

  //-------------- board settings
  RComboBox * cbbClockSource[MaxNumberOfDigitizer];
  RComboBox * cbbEnClockFrontPanel[MaxNumberOfDigitizer];
  QCheckBox * ckbStartSource[MaxNumberOfDigitizer][5];
  QCheckBox * ckbGlbTrgSource[MaxNumberOfDigitizer][5];
  RComboBox * cbbTrgOut[MaxNumberOfDigitizer];
  RComboBox * cbbGPIO[MaxNumberOfDigitizer];
  RComboBox * cbbAutoDisarmAcq[MaxNumberOfDigitizer];
  RComboBox * cbbBusyIn[MaxNumberOfDigitizer];
  RComboBox * cbbStatEvents[MaxNumberOfDigitizer];
  RComboBox * cbbDataReduction[MaxNumberOfDigitizer];
  RComboBox * cbbSyncOut[MaxNumberOfDigitizer];
  RComboBox * cbbBoardVetoSource[MaxNumberOfDigitizer];
  RSpinBox  * dsbBdVetoWidth[MaxNumberOfDigitizer];
  RComboBox * cbbBdVetoPolarity[MaxNumberOfDigitizer];
  RComboBox * cbbIOLevel[MaxNumberOfDigitizer];
  RSpinBox  * spbRunDelay[MaxNumberOfDigitizer];
  RSpinBox * dsbVolatileClockOutDelay[MaxNumberOfDigitizer];
  RSpinBox * dsbClockOutDelay[MaxNumberOfDigitizer];

  //-------------- Test pulse
  RSpinBox * dsbTestPuslePeriod[MaxNumberOfDigitizer];
  RSpinBox * dsbTestPusleWidth[MaxNumberOfDigitizer];
  RSpinBox * spbTestPusleLowLevel[MaxNumberOfDigitizer];
  RSpinBox * spbTestPusleHighLevel[MaxNumberOfDigitizer];

  RSpinBox * sbIPEAmplitude[MaxNumberOfDigitizer];
  RSpinBox * sbIPEBaseline[MaxNumberOfDigitizer];
  RSpinBox * sbIPEDecayTime[MaxNumberOfDigitizer];
  RSpinBox * sbIPERate[MaxNumberOfDigitizer];
  RComboBox * cbIPETimeMode[MaxNumberOfDigitizer];

  //-------------- VGA
  RSpinBox * VGA[MaxNumberOfDigitizer][4];

  //-------------- ITL-A/B
  RComboBox * cbITLAMainLogic[MaxNumberOfDigitizer];
  RSpinBox  * sbITLAMajority[MaxNumberOfDigitizer];
  RComboBox * cbITLAPairLogic[MaxNumberOfDigitizer];
  RComboBox * cbITLAPolarity[MaxNumberOfDigitizer];
  RSpinBox  * sbITLAGateWidth[MaxNumberOfDigitizer];

  RComboBox * cbITLBMainLogic[MaxNumberOfDigitizer];
  RComboBox * cbITLBPairLogic[MaxNumberOfDigitizer];
  RComboBox * cbITLBPolarity[MaxNumberOfDigitizer];
  RSpinBox  * sbITLBMajority[MaxNumberOfDigitizer];
  RSpinBox  * sbITLBGateWidth[MaxNumberOfDigitizer];

  QPushButton * chITLConnect[MaxNumberOfDigitizer][MaxNumberOfChannel][2]; // 0 for A, 1 for B
  unsigned short ITLConnectStatus[MaxNumberOfDigitizer][MaxNumberOfChannel]; // 0 = disabled, 1 = A, 2 = B

  //-------------- LVDS
  RComboBox * cbLVDSMode[MaxNumberOfDigitizer][4];
  RComboBox * cbLVDSDirection[MaxNumberOfDigitizer][4];
  QLineEdit * leLVDSIOReg[MaxNumberOfDigitizer];

  //-------------- DAC output
  RComboBox * cbDACoutMode[MaxNumberOfDigitizer];
  RSpinBox *  sbDACoutStaticLevel[MaxNumberOfDigitizer];
  RSpinBox *  sbDACoutChSelect[MaxNumberOfDigitizer];

  //--------------- trigger map
  //RComboBox * cbAllEvtTrigger[MaxNumberOfDigitizer];
  //RComboBox * cbAllWaveTrigger[MaxNumberOfDigitizer];
  //RComboBox * cbAllCoinMask[MaxNumberOfDigitizer];
  //RComboBox * cbAllAntiCoinMask[MaxNumberOfDigitizer];
  //RSpinBox  * sbAllCoinLength[MaxNumberOfDigitizer];
  QPushButton * trgMap[MaxNumberOfDigitizer][MaxNumberOfChannel][MaxNumberOfChannel];
  bool trgMapClickStatus[MaxNumberOfDigitizer][MaxNumberOfChannel][MaxNumberOfChannel];

  //--------------- Channel status
  QPushButton * chStatus[MaxNumberOfDigitizer][MaxNumberOfChannel][9];
  QLineEdit   * chGainFactor[MaxNumberOfDigitizer][MaxNumberOfChannel];
  QLineEdit   * chADCToVolts[MaxNumberOfDigitizer][MaxNumberOfChannel];

  //--------------- Group settings
  RSpinBox * spbInputDelay[MaxNumberOfDigitizer][MaxNumberOfGroup];

  //--------------- Channel settings
  RComboBox * cbChPick[MaxNumberOfDigitizer];

  RComboBox * cbbOnOff[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbRecordLength[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbPreTrigger[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbDCOffset[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbThreshold[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbParity[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbWaveSource[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbWaveRes[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbWaveSave[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbEvtTrigger[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbWaveTrigger[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbCoinMask[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbAntiCoinMask[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbCoinLength[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  QLineEdit * leTriggerMask[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbChVetoSrc[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbADCVetoWidth[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbSelfTriggerWidth[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbEventSelector[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbWaveSelector[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbEnergySkimLow[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbEnergySkimHigh[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbAnaProbe0[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbAnaProbe1[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbDigProbe0[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbDigProbe1[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbDigProbe2[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbDigProbe3[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  //........... PHA
  RSpinBox  * spbInputRiseTime[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbTriggerGuard[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbLowFilter[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RSpinBox  * spbTrapRiseTime[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbTrapFlatTop[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbTrapPoleZero[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RSpinBox  * spbPeaking[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbBaselineGuard[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbPileupGuard[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbBaselineAvg[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbFineGain[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbPeakingAvg[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  //.............. PSD
  RComboBox * cbbADCInputBaselineAvg[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbAbsBaseline[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbADCInputBaselineGuard[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbTimeFilterReTriggerGuard[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbTriggerHysteresis[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RComboBox * cbbTriggerFilter[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbCFDDelay[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbCFDFraction[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbSmoothingFactor[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbChargeSmooting[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbTimeFilterSmoothing[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbPileupGap[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RSpinBox  * spbGateLong[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbGateShort[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbGateOffset[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbLongChargeIntergratorPedestal[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RSpinBox  * spbShortChargeIntergratorPedestal[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbEnergyGain[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  RSpinBox  * spbNeutronThreshold[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbEventNeutronReject[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];
  RComboBox * cbbWaveNeutronReject[MaxNumberOfDigitizer][MaxNumberOfChannel + 1];

  //-------------------------
  QLineEdit * leSettingFile[MaxNumberOfDigitizer];

  
  void SetStartSource();
  void SetGlobalTriggerSource();

  /// Label at (row, col) spanning labelSpan columns, the widget right after it, spanning srow x scol.
  /// An empty labelTxt makes no label; the widget then goes at (row, col).
  void SetupComboBox(RComboBox * &cbb, const Reg & para, int ch_index, bool isMaster, QString labelTxt, QGridLayout * layout, int row, int col, int srow = 1, int scol = 1, int labelSpan = 1);
  /// As SetupComboBox. Integer values are clamped and snapped to the parameter's step by
  /// Digitizer2Gen::WriteValue; snapToStep snaps a decimal box (which the base does not) on Enter.
  void SetupSpinBox(RSpinBox * &spb, const Reg & para, int ch_index, bool isMaster,  QString labelTxt, QGridLayout * layout, int row, int col, int srow = 1, int scol = 1, int labelSpan = 1, bool snapToStep = false);

  void SyncComboBox(RComboBox *(&cbb)[][MaxNumberOfChannel+1], int ch);
  void SyncSpinBox(RSpinBox *(&spb)[][MaxNumberOfChannel+1], int ch);

  void SetupComboBoxTab(RComboBox *(&cbb)[][MaxNumberOfChannel+1], const Reg & para, QString text, QTabWidget * tabWidget, int iDigi, int nChannel, int nCol = 4);
  void SetupSpinBoxTab(RSpinBox *(&spb)[][MaxNumberOfChannel+1], const Reg & para, QString text, QTabWidget * tabWidget, int iDigi, int nChannel);

  /// Which parameter the Inquiry/Copy row is editing. The two combo boxes hold the NAMES of the
  /// selected board's own table, so the index means something only against that table: a PSD board
  /// at index 12 is PSD::DIG::AllSettings[12], and the PHA table's [12] is a different parameter
  /// with a different type and range. Before these helpers the write handlers indexed the PHA table
  /// unconditionally, so a PSD board was written through the wrong row of the board while the
  /// display next to it came from the right one. master:ab52d29.
  ///
  /// Reference, not value: the tables are static globals, and Reg carries three answer pairs.
  const Reg & IQBoardPara() const;
  const Reg & IQChannelPara() const;

  /// One channel's widgets, filled from the cache. (row, ch): the widget ROW and the channel whose
  /// value it shows, which differ on the "all channels" row. See the definitions: these three
  /// replace the copies the refresh and the two channel pickers each kept of the same list.
  void FillCommonChannelWidgets(int row, int ch);
  void FillPHAChannelWidgets(int row, int ch);
  void FillPSDChannelWidgets(int row, int ch);

  void FillComboBoxValueFromMemory(RComboBox * &cbb, const Reg & para, int ch_index = -1);
  void FillSpinBoxValueFromMemory(RSpinBox * &spb, const Reg & para, int ch_index = -1 );

  void SetupPHAChannels(unsigned short digiID);
  void SetupPSDChannels(unsigned short digiID);

  void ReadBoardSetting(int cbIndex);
  void ReadChannelSetting(int cbIndex);

  bool CheckDigitizersCanCopy();
  void CheckRadioAndCheckedButtons();
  bool CopyChannelSettings(int digiFrom, int chFrom, int digiTo, int chTo);
  bool CopyBoardSettings();
  bool CopyWholeDigitizer();

};



#endif