#ifndef DIGI_MANAGER_H
#define DIGI_MANAGER_H

#include <string>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>

#include "macro.h"
#include "ClassDigitizer2Gen.h"
#include "BrokerClient.h"

class DigiManager {
public:

  enum class Mode { Standalone, Broker };

  DigiManager(Mode mode);
  ~DigiManager();

  Mode GetMode() const { return mode; }

  //=== Connection (broker mode only) ===
  int  Connect(const std::string& cmdEndpoint, const std::string& pubEndpoint);
  void Disconnect();

  //=== Digitizer lifecycle ===
  int  OpenDigitizer(const std::string& url);   // returns index or -1
  void CloseDigitizer(int index);
  void CloseAll();                               // standalone: close all; broker: disconnect
  int  GetNumDigitizers() const { return nDigi; }

  //=== Info queries ===
  int          GetNChannels(int digi) const;
  unsigned int GetSerialNumber(int digi) const;
  std::string  GetModelName(int digi) const;
  std::string  GetFPGAType(int digi) const;
  unsigned int GetFPGAVersion(int digi) const; // for the elog template's <Bd:FPGAVer>
  unsigned short GetTick2ns(int digi) const;
  bool         IsDummy(int digi) const;
  bool         IsDigiConnected(int digi) const;

  //=== Parameter access ===
  std::string ReadValue(int digi, const Reg& reg, int ch = -1);       // reads from hardware, updates cache
  std::string ReadValueFromCache(int digi, const Reg& reg, int ch = 0); // reads from memory cache only
  bool        WriteValue(int digi, const Reg& reg, const std::string& value, int ch = -1); // writes to hardware, updates cache
  void        SendCommand(int digi, const Reg& reg);
  void        SendCommand(int digi, const std::string& cmd);

  //=== ACQ control ===
  void StartACQ(int digi, int dataFormat, bool saveData, const std::string& fileNameBase = "");
  /// Stops one board and waits for its read thread, capped at DrainTimeoutMs (macro.h). False =
  /// the thread was still draining at the cap, and *drainMissedSN then names the board(s): one
  /// serial number standalone, in broker mode whatever the daemon reported, "/"-joined. Callers
  /// must not treat a false as cosmetic -- it says the run's files cannot be verified complete.
  bool StopACQ(int digi, std::string * drainMissedSN = nullptr);
  bool IsACQOn(int digi) const;

  //=== File I/O ===
  void     SetSaveData(int digi, bool onOff);
  void     OpenFile(int digi, const std::string& fileName);
  void     CloseFile(int digi);
  uint64_t GetTotalFileSize(int digi) const;
  /// for the elog template's <Bd:NumberOfFile> and <Bd:FileName>.
  /// number of files = GetOutFileIndex() + 1; both return 0 / "" when unknown.
  int         GetOutFileIndex(int digi) const;
  std::string GetOutFileName(int digi) const;

  //=== Settings ===
  void        SaveSettings(int digi, const std::string& fileName);
  /// false = THE BOARD WAS NOT TOLD, with the reason in `why`. Was void.
  /// LOAD-SILENT: the settings panel used to call the LOCAL digitizer object's
  /// LoadSettingsFromFile() directly, which in broker mode is a dummy whose only board write is
  /// guarded by `&& isConnected` -- so memory took the new values, the board kept the old ones,
  /// the call returned true, and the GUI reported "Loaded settings file ...". Measured: a file
  /// with ch0 DCOffset 50.001 loaded over a board set to 25 left the board at 25.000 while the
  /// dummy cache said 50.001. Route through HERE instead, which has always had a broker branch.
  ///
  /// A DUMMY returns false on purpose -- it cannot write a board -- so callers must not treat a
  /// dummy's "failure" as a regression. The pure-cache round trip is still testable by calling
  /// Digitizer2Gen::LoadSettingsFromFile() directly, which is what check_ch_setting_table does.
  bool        LoadSettings(int digi, const std::string& fileName, std::string* why = nullptr);
  /// ---------------------------------------------------- setting file vs board (open-time restore)
  /// The file is parsed once and kept; the two calls below are then pure comparisons of it with what
  /// the board reported. Both work in EITHER mode, which is why they are here and not just on the
  /// digitizer object: the diff reads settings MEMORY, and in broker mode this process's memory is
  /// the dummy's cache -- filled by the bulk dump ReadAllSettings() pulls from the daemon as the
  /// board is opened. So cache == board at that moment in both modes, which is the precondition the
  /// diff needs. If something has written since, call ReadAllSettings() again first.
  std::vector<Digitizer2Gen::SettingDiff> DiffWithSettings(
      int digi, const std::vector<Digitizer2Gen::SettingLine> & lines) const;
  /// Write a diff list -- the restore the operator agreed to. ONE entry point on purpose: in broker
  /// mode the board write happens in the daemon and answers as (requested, readback, status), and in
  /// standalone it happens here with a read-back; DigiManager::WriteValue is the one place both are
  /// reported honestly (change log, refusal reason, setinrun guard). master's ApplySettings writes
  /// raw paths because it has only the one process; doing the same here would log the cache write as
  /// if it were the board, which is the P36 mistake in a new place.
  /// Returns the number of writes the board refused; *nWritten counts what was attempted.
  int         ApplySettingDiffs(int digi, const std::vector<Digitizer2Gen::SettingDiff> & diffs,
                                const std::string & logTitle, int * nWritten = nullptr);
  void        SetSettingFileName(int digi, const std::string& fileName);
  std::string GetSettingFileName(int digi) const;

  void ReadAllSettings(int digi);
  /// Store one broadcast parameter into this process's dummy cache (GUI thread only).
  void ApplyParamToCache(int digi, const std::string& path, const std::string& value);

  //=== Data access (same ring buffer types in both modes) ===
  RingBuffer<HitSummary, RingBufferSize>&           GetRingBuffer(int digi, int ch);
  RingBuffer<TraceSnapshot, TraceRingBufferSize>&   GetTraceRingBuffer(int digi);

  //=== Scalar data ===
  struct ScalarSnapshot {
    uint32_t trgRate[MaxNumberOfChannel];
    uint64_t savedCount[MaxNumberOfChannel];
    float    acceptRate[MaxNumberOfChannel];
    uint64_t realTime[MaxNumberOfChannel];
    uint64_t totalFileSize;
    bool     acqOn;
    uint32_t ledStatus;
    uint32_t acqStatus;
    uint32_t tempADC[8];
  };
  ScalarSnapshot GetScalarSnapshot(int digi);

  //=== Callbacks ===
  std::function<void(int digiIndex)>            onScalarUpdate;
  std::function<void(int digiIndex, int nHits)> onHitSummary;
  std::function<void(int digiIndex)>            onTraceSnapshot;
  std::function<void(const std::string& msg)>   onLogMessage;
  /// Server-side parameter write (from ANY client, incl. the CLI). NOT yet applied to the
  /// local cache -- the dummy's Reg strings have no lock, so the receiver must call
  /// ApplyParamToCache() from the GUI thread before refreshing widgets.
  /// path is the full FELib parameter path.
  std::function<void(int digiIndex, const std::string& path, const std::string& value)> onParamChanged;
  /// Lifecycle events broadcast by the broker (ACQ start/stop from any client, digi open/close,
  /// SETTINGS_DIRTY after a server-side Reset/LoadSettings). Subscription-thread context.
  std::function<void(StatusEvent event, int digiIndex)> onStatusChange;

  //=== Direct access (standalone only, for compatibility during migration) ===
  Digitizer2Gen* GetDigitizer(int digi);

private:
  Mode mode;
  int  nDigi;

  //--- Standalone mode ---
  Digitizer2Gen* digi[MaxNumberOfDigitizer];
  std::thread    readThread[MaxNumberOfDigitizer];
  std::atomic<bool> readThreadStop[MaxNumberOfDigitizer];
  /// Set by ReadDataLoop() on its way out. Lets the stop/close paths bound their wait without
  /// detaching (see WaitForReadThreadDone in macro.h).
  std::atomic<bool> readThreadDone[MaxNumberOfDigitizer];
  /// Throttle for the file-open/write-failure warning raised in ReadDataLoop(). Written by that
  /// thread only. Initialised to the distant past so the FIRST failure warns immediately rather
  /// than waiting out the 10 s window.
  std::chrono::steady_clock::time_point lastFileWarn[MaxNumberOfDigitizer];
  bool           isSaveData[MaxNumberOfDigitizer];
  std::mutex     digiMutex[MaxNumberOfDigitizer];

  void ReadDataLoop(int digiIndex);

  //--- Broker mode ---
  BrokerClient*  client;

  struct DigiInfoCache {
    uint32_t serialNumber = 0;
    std::string modelName;
    std::string fpgaType;
    uint16_t nChannels = 0;
    uint16_t tick2ns = 0;
    uint32_t fpgaVersion = 0;
    /// The firmware date. Not decoration: it and modelName decide which settings a board HAS (the
    /// InputDelay group only from 2023091800 on and not on a VX2730, the VGA ones only on a VX2745
    /// in PHA), so the local dummy needs them to decode a setting file's ids the way the daemon's own
    /// object does. See Digitizer2Gen::RegForId.
    uint32_t cupVersion = 0;
    bool isConnected = false;
    bool isDummy = false;
    std::string settingFileName;
  };
  DigiInfoCache infoCache[MaxNumberOfDigitizer];

  void RefreshDigiInfo(int index);
};

#endif // DIGI_MANAGER_H
