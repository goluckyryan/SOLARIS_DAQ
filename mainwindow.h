#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QWidget>
#include <QMainWindow>
#include <QTabWidget>
#include <QPlainTextEdit>
#include <QFile>
#include <qdebug.h>
#include <QDateTime>
#include <QScrollBar>
#include <QPushButton>
#include <QComboBox>
#include <QLabel>
#include <QTimer>
#include <QThread>


#include <vector>
#include <time.h> // time in nano-sec

#include "macro.h"
#include "ClassDigitizer2Gen.h"
#include "ClassInfluxDB.h"
#include "ClassElog.h"
#include "ClassElogTemplate.h"

#include "CustomThreads.h"

#include "digiSettingsPanel.h"
#include "scope.h"
#include "SOLARISpanel.h"
#include "SingleHistograms.h"
#include "Analyzer.h"

const int chromeWindowID = -1; // disable capture screenshot

//^#===================================================== MainWindow
class MainWindow : public QMainWindow{
  Q_OBJECT

public:
  MainWindow(QWidget *parent = nullptr);
  ~MainWindow();

private slots:

  void OpenDigitizers();
  void CloseDigitizers();

  void OpenScope();  
  void OpenDigitizersSettings();
  void OpenSyncHelper();

  void OpenSOLARISpanel();
  bool CheckSOLARISpanelOK();

  int  StartACQ(); // return 1 when ACQ start
  void StopACQ();
  void AutoRun();
  void SetRunControls(bool running);

  void OpenScaler();
  void EnsureStatEvents(int i);   ///< turn the board statistics on if allowed, and log it
  void SetUpScalar();
  void CleanUpScalar();
  void UpdateScalar();

  void ProgramSettingsPanel();
  bool LoadProgramSettings();
  void SaveProgramSettings();
  void UpdateDataPaths();
  void DecodeIPList();
  void SetupInflux();
  void LogInfluxVersion();
  QString InfluxVersionText(const InfluxDB * db) const;
  void SetupElog();
  void LogElogVersion();
  /// the elog logbook name. Derived, never cached: expName changes in LoadExpNameSh(),
  /// CreateNewExperiment() and ChangeExperiment() without passing by the Program Settings.
  QString GetElogName() const { return (ElogNameSameAsExp || ElogName.isEmpty()) ? expName : ElogName; }
  void OpenDirectory(int id);

  void SetupNewExpPanel();
  bool LoadExpNameSh();
  void CreateNewExperiment(const QString newExpName);
  void ChangeExperiment(const QString newExpName);
  void WriteExpNameSh();
  void CreateFolder(QString path, QString AdditionalMsg);
  void CreateRawDataFolder();
  void CreateDataSymbolicLink();

  void closeEvent(QCloseEvent * event){
    if( digiSetting ) digiSetting->close();
    if( scope ) scope->close();
    if( solarisSetting ) solarisSetting->close();
    event->accept();
  }

  void resizeEvent(QResizeEvent * event);
  void RepositionScalar();

  void OpenSingleHistograms();
  void OpenAnalyzer();

  void WriteElog(QString htmlText, QString subject = "", QString category = "",  int runNumber = 0);
  void AppendElog(QString appendHtmlText, int screenID = -1);

  /// build the elog entry from elog.template. subject/category are only filled for the start Run
  /// section. Falls back to the built-in text when the template is missing or has no such section.
  QString BuildElogMsg(ElogSection sec, QString * subject = nullptr, QString * category = nullptr);

  void WriteRunTimeStampDat(bool isStartRun, QString timeStr);
  void CloseRunTimeStampRow(const QString & note);  /// terminates the stop row started above
  QString RunTimeStampPath(const QString & ext) const;

private:

  static Digitizer2Gen ** digi; 
  unsigned short nDigi;
  unsigned short nDigiConnected = 0;
  int maxNumChannelAcrossDigitizer = 0;

  //@----- log msg
  QPlainTextEdit * logInfo;
  void LogMsg(QString msg);
  void LogMsgNow(QString msg);
  bool logMsgHTMLMode = true;

  /// Every LogMsg line is also appended to expDataPath/Logs/Log_<time>.dat and flushed at once,
  /// so a crash loses nothing. OpenLogFile() follows expDataPath: a new experiment gets its own file.
  QFile * logFile = nullptr;
  void OpenLogFile();
  void CloseLogFile();
  void LogToFileOnly(const QString & plainText);

  /// Receives Digitizer2Gen::changeLogger: logs every setting change as "old -> new". A group with
  /// many changes shows a summary line; the full list then goes to the log file only.
  void LogSettingChanges(unsigned int serialNumber, const QString & title, const std::vector<SettingChange> & changes);
    
  //@----- buttons
  QPushButton * bnProgramSettings;
  QPushButton * bnNewExp;
  QLineEdit   * leExpName;

  QPushButton * bnSyncHelper;
  QPushButton * bnOpenDigitizers;
  QPushButton * bnCloseDigitizers;
  
  QPushButton * bnDigiSettings;
  QPushButton * bnSOLSettings;


  //@-----  scope
  Scope * scope;
  QPushButton * bnOpenScope;

  //@----- scalar;
  QMainWindow  * scalar;
  QGridLayout  * scalarLayout;
  TimingThread * scalarThread;
  QPushButton  * bnOpenScalar;
  /// The scalar panel is torn down and rebuilt whenever the digitizer list changes, so these
  /// cannot be plain fixed arrays -- but they used to be hand-managed new[]/delete[], and
  /// CleanUpScalar() recovered the inner lengths by asking the digitizers for their channel
  /// count again at delete time. If a board had been reopened with a different count in between,
  /// that freed the wrong number of widgets. The vectors carry their own lengths.
  /// The QWidgets they point at are owned by scalarBoxes: one container per column (channel
  /// numbers, then one per board), deleted by CleanUpScalar(). See SetUpScalar() for why the
  /// widgets are not all direct children of scalarLayout.
  std::vector<QWidget *> scalarBoxes;
  std::vector<QLabel *> lbFileSize;
  std::vector<std::vector<QLineEdit *>> leTriggers;
  std::vector<std::vector<QLineEdit *>> leAccepted;
  QLabel       * lbLastUpdateTime;
  QLabel       * lbScalarACQStatus;
  bool           scalarOutputInflux;

  InfluxDB     * influx;
  Elog         * elog;

  //@------ ACQ things
  QPushButton * bnStartACQ;
  QPushButton * bnStopACQ;
  QCheckBox   * chkSaveRun;
  QComboBox   * cbAutoRun;
  QComboBox * cbDataFormat;
  QLineEdit   * leRunID;
  QLineEdit   * leRawDataPath;
  QLineEdit   * leRunComment;
  ReadDataThread ** readDataThread;   
  QString startComment;
  QString stopComment;
  QString appendComment;
  /// Non-empty when StopACQ() had to force stop a board that did not drain in time, i.e. the
  /// run's files are truncated. Set in StopACQ(), cleared in StartACQ(), exposed to the elog
  /// template as <DrainWarning> and folded into stopComment for the RunTimeStamp records.
  QString drainWarning;
  bool needManualComment;
  bool isACQRunning;
  QTimer * runTimer;

  bool ACQStopButtonPressed;

  //@----- digi Setting panel
  DigiSettingsPanel * digiSetting;

  //@----- SOLARIS setting panel
  SOLARISpanel * solarisSetting;
  std::vector<std::vector<int>> mapping;
  QStringList detType;
  std::vector<int> detMaxID;
  std::vector<int> detGroupID;
  QStringList detGroupName;

  //@----- Program settings
  QLineEdit * lAnalysisPath; //for git
  QLineEdit * lExpDataPath; 

  QLineEdit * lExpName;

  QLineEdit * lIPDomain;
  QLineEdit * lDatbaseIP;
  QLineEdit * lDatbaseName;
  QLineEdit * lDatbaseToken;
  QLineEdit * lElogName;
  QCheckBox * chkElogSameAsExp;
  QLineEdit * lElogIP;
  QLineEdit * lElogPort;
  QCheckBox * chkElogSSL;
  QLineEdit * lElogUser;
  QLineEdit * lElogPWD;

  bool isSaveSubFolder;

  /// A board whose setting file differs from what it reported at opening.
  struct SettingsRestore { int digi; QString file; std::vector<Digitizer2Gen::SettingLine> lines; std::vector<Digitizer2Gen::SettingDiff> diffs; };
  /// One dialog for all such boards: lists the differences, asks which boards to restore, and
  /// writes only the differing settings of the boards chosen.
  void PromptSettingsRestore(std::vector<SettingsRestore> & pending);

  QStringList existGitBranches;

  QString programPath;
  QString analysisPath;
  QString masterExpDataPath;
  QString expDataPath;
  QString rawDataPath;
  QString rootDataPath;
  QString IPListStr;
  QStringList IPList;
  QString DatabaseIP;
  QString DatabaseName;
  QString DatabaseToken;
  QString ElogIP;
  QString ElogPort;
  bool ElogUseSSL;
  QString ElogUser;
  QString ElogPWD;
  QString ElogName;          /// only meaningful when ElogNameSameAsExp == false, use GetElogName()
  bool    ElogNameSameAsExp; /// default true: the logbook is the experiment name

  //@------ experiment settings
  bool isGitExist;
  bool useGit;
  QString expName;
  int runID;
  QString runIDStr;

  //@------ board counters, kept for the elog's <SavedCount> and <Realtime>
  unsigned long oldSavedCount[MaxNumberOfDigitizer][MaxNumberOfChannel];
  unsigned long oldTimeStamp[MaxNumberOfDigitizer][MaxNumberOfChannel];

  //@------ calculate instant accept Rate, from the hits actually delivered (Digitizer2Gen::GetAcceptedCount)
  uint64_t oldAcceptedCount[MaxNumberOfDigitizer][MaxNumberOfChannel];
  int64_t  oldAcceptedTimeNs[MaxNumberOfDigitizer]; /// steady_clock, one per board; 0 = no baseline yet

  //@------ last rates seen by UpdateScalar(), for the elog template
  double lastSelfTrgRate[MaxNumberOfDigitizer][MaxNumberOfChannel];
  double lastAcceptedRate[MaxNumberOfDigitizer][MaxNumberOfChannel];

  //@------ elog template
  ElogTemplate * elogTemplate;
  QString runFolderPath;        /// where the raw files of the present run go
  QDateTime runStartDateTime;   /// for <StartTime> and <Duration>
  QDateTime runStopDateTime;    /// for <StopTime>, the moment the ACQ stopped, not the moment the elog is posted

  //@------ connection between pannels
  void UpdateAllPanel(int panelID);

  //@------ custom comment;
  QPushButton * bnComment;
  void AppendComment();

  /// The one-line OK/Cancel comment prompt. It existed verbatim three times -- start run, stop
  /// run, append -- differing only in the window title and the label. Returns false on Cancel;
  /// `text` is written only on OK.
  bool AskRunComment(const QString & title, const QString & labelHtml, QString & text);

  QString maskText(const QString &password) {
    if (password.length() <= 3) {
      return password; // No masking needed for short passwords
    } else if (password.length() <= 10) {
      QString maskedPassword = password.left(3);
      maskedPassword += QString("*").repeated(password.length() - 3);
      return maskedPassword;
    } else {
      return password.left(3) + QString("*").repeated(7);
    }
  }

  //@------ single spectra

  QPushButton * bnSingleHistograms;
  SingleHistograms * singleHistograms;

  QPushButton * bnAnalyzer;
  Analyzer * analyzer;

};


#endif // MAINWINDOW_H
