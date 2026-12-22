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
#include <atomic>
#include <QThread>

#include <QChart>
#include <QLineSeries>

#include <vector>
#include <time.h> // time in nano-sec

#include "macro.h"
#include "ClassDigitizer2Gen.h"
#include "DigiManager.h"
// #include "influxdb.h"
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
  void CloseDigitizers(bool closeRemote = true);

  void OpenScope();  
  void OpenDigitizersSettings();
  void OpenSyncHelper();

  void OpenSOLARISpanel();
  bool CheckSOLARISpanelOK();

  int  StartACQ(); // return 1 when ACQ start
  void StopACQ();
  void AutoRun();

  void OpenScaler();
  void SetUpScalar();
  void CleanUpScalar();
  void UpdateScalar();

  void ProgramSettingsPanel();
  bool LoadProgramSettings();
  void SaveProgramSettings();
  void DecodeIPList();
  void SetupInflux();
  void SetupElog();

  /// LogMsg, painted at once. master:P39d -- for a message followed by blocking work on the GUI
  /// thread, which would otherwise appear only after that work.
  void LogMsgNow(QString msg);
  /// The version from the last CheckInfluxVersion() as text, or why there is none.
  QString InfluxVersionText(const InfluxDB * db) const;
  /// Ask the database server its version and log it, on its own short-lived connection.
  void LogInfluxVersion();
  /// Log the elog server's version and the local elog client's.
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
  /// Terminates the row WriteRunTimeStampDat() began for a stop run, putting the run's outcome in
  /// a field of its own. Separate call because RunTimeStamp.csv is read as a table and the outcome
  /// has to land in a COLUMN, which means the row cannot be finished when the stop time is
  /// written. Unlike master this branch already knows the outcome at that point -- DigiManager owns
  /// the drain wait -- but the split is kept anyway: master's runs and ours go into the same
  /// experiment directory, and a csv whose stop rows are 4 fields here and 5 there is unusable.
  void CloseRunTimeStampRow(const QString & note);

signals :

private:

  /// ---------------------------------------------------------- open-time settings restore (master 033f4c3)
  /// A board whose saved setting file differs from what the board itself reported when it was opened.
  /// Declared here, not in the slot section: the vector of these is a parameter type, and nothing
  /// needs to invoke it across a connection.
  struct SettingsRestore {
    int digi;
    QString file;
    std::vector<Digitizer2Gen::SettingLine> lines;
    std::vector<Digitizer2Gen::SettingDiff> diffs;
  };
  /// ONE dialog for all such boards: the differences as a table, a per-board checkbox, and three
  /// answers -- restore (file -> board, only the differing settings), update the file (board -> file,
  /// old file kept as .bak), or keep both and change neither. Called before the panels are built, so
  /// what the operator sees in the panel afterwards is what the board ended up with.
  void PromptSettingsRestore(std::vector<SettingsRestore> & pending);

  DigiManager * digiManager;
  unsigned short nDigi;
  unsigned short nDigiConnected = 0;
  int maxNumChannelAcrossDigitizer = 0;

  //@----- log msg
  QPlainTextEdit * logInfo;
  void LogMsg(QString msg);
  bool logMsgHTMLMode = true;

  /// Every LogMsg line is ALSO appended to expDataPath/Logs/Log_<time>.dat and flushed at once,
  /// so a crash loses nothing and a run's log lives with the run. OpenLogFile() follows
  /// expDataPath, so a new experiment gets its own file. master:13455f8 (P36) -- ours differs in
  /// one respect: this branch wrote the log once, in the destructor, so a crash took the whole
  /// session's record with it.
  QFile * logFile = nullptr;
  void OpenLogFile();
  void CloseLogFile();
  void LogToFileOnly(const QString & plainText);

  /// Receives Digitizer2Gen::changeLogger: logs every setting change as old -> new. A group with
  /// many changes shows a summary line on screen and puts the full list in the log file.
  void LogSettingChanges(unsigned int serialNumber, const QString & title,
                         const std::vector<SettingChange> & changes);
    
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
  QLabel      ** lbFileSize;// need to delete manually
  QLineEdit  *** leTrigger; // need to delete manually
  QLineEdit  *** leAccept; // need to delete manually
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
  // ReadDataThread managed by DigiManager
  QString startComment;
  QString stopComment;
  QString appendComment;
  /// Non-empty when a board was still draining at the drain cap (DrainTimeoutMs, macro.h), so the
  /// run's files cannot be certified complete. Set by StopACQ(), cleared by StartACQ(), and it
  /// leaves this session three ways: folded into stopComment (elog <StopComment>/<RunComment> and
  /// the RunTimeStamp files), as its own RunTimeStamp.csv field, and as the elog <DrainWarning>
  /// var. master's same-named member (9cbd0ae); the wording differs because this branch does not
  /// force-stop the thread, it warns and keeps waiting.
  QString drainWarning;
  bool needManualComment;
  bool isACQRunning;
  QTimer * runTimer;
  /// Bit per digitizer: a settings-refetch for that board is queued (coalesces bursts of
  /// EVT_SETTINGS_DIRTY). Cleared by the queued handler on the GUI thread.
  std::atomic<unsigned int> settingsDirty{0};
  QElapsedTimer elapsedTimer;
  unsigned int autoRunStartRunID;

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
  QCheckBox * chkBrokerMode;
  QLineEdit * lBrokerIP;
  QLineEdit * lBrokerCmdPort;
  QLineEdit * lBrokerPubPort;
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

  QCheckBox * chkSaveSubFolder;
  bool isSaveSubFolder;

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
  /// true ONLY while the constructor's broker auto-connect is running OpenDigitizers(). master has
  /// no such path: there OpenDigitizers is only ever the button's slot, so logging the two server
  /// versions there is free. Here it would be a DUPLICATE (LoadProgramSettings has already run
  /// SetupInflux, which logs the same string) plus up to ~5 s of blocking curl before the window is
  /// shown. See the guard in MainWindow::OpenDigitizers().
  bool autoOpenFromCtor = false;

  QString ElogIP;
  QString ElogPort;
  bool ElogUseSSL;
  QString ElogUser;
  QString ElogPWD;
  QString ElogName;          /// only meaningful when ElogNameSameAsExp == false, use GetElogName()
  bool    ElogNameSameAsExp; /// default true: the logbook is the experiment name

  //@------ broker settings
  bool useBrokerMode;
  QString brokerIP;
  int brokerCmdPort;
  int brokerPubPort;

  //@------ experiment settings
  bool isGitExist;
  bool useGit;
  QString expName;
  int runID;
  QString runIDStr;

  //@------ calculate instant accept Rate
  unsigned long oldSavedCount[MaxNumberOfDigitizer][MaxNumberOfChannel];
  unsigned long oldTimeStamp[MaxNumberOfDigitizer][MaxNumberOfChannel];

  //@------ accept rate, from hits ReadData() actually delivered (see macro.h AcceptRateFromDelta).
  /// NOT the board's ChannelSavedCount, which counts BEFORE the hardware coincidence. P16a.
  /// These are the STANDALONE half; broker mode receives its own from PUB_SCALAR, computed by
  /// BrokerServer::PublishScalar with the same helper. Two processes, one formula.
  uint64_t oldAcceptedCount[MaxNumberOfDigitizer][MaxNumberOfChannel];
  int64_t  oldAcceptedTimeNs[MaxNumberOfDigitizer];  /// host steady_clock; 0 = no baseline yet

  //@------ last rates seen by UpdateScalar(), for the elog template
  double lastTrgRate[MaxNumberOfDigitizer][MaxNumberOfChannel];
  double lastAcceptRate[MaxNumberOfDigitizer][MaxNumberOfChannel];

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
