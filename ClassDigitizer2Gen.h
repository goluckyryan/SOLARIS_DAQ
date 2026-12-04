#ifndef  DIGITIZER_CLASS_H
#define  DIGITIZER_CLASS_H


#include <CAEN_FELib.h>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "Hit.h"
#include "LeanHit.h"
#include "RingBuffer.h"
#include "RawDecoder.h"

/// UL, and parenthesised. As bare `2*1024*1024*1024` this is signed-int overflow, i.e. undefined;
/// it only produced the intended value because its single use casts the leading 2 to unsigned,
/// which quietly made the whole expression unsigned arithmetic. Any other use would have been UB.
#define MaxOutFileSize (2UL*1024*1024*1024)  //2GB
#define MaxNumberOfChannel 64
#define MaxNumberOfGroup 16
#define RingBufferSize 10000

struct HitSummary {
  uint16_t energy;
  uint16_t energy_short;
};

#define TraceRingBufferSize 10

struct TraceSnapshot {
  int32_t analog_probes[2][MaxTraceLenght];
  uint8_t digital_probes[4][MaxTraceLenght];
  size_t traceLenght;
};

#include "DigiParameters.h"

/// One setting change, for the change log (see Digitizer2Gen::changeLogger).
struct SettingChange {
  std::string para;      /// parameter name, e.g. "ChThreshold"
  std::string where;     /// "CH:5", "CH:All", "VGA:0", ... ; empty for a board setting
  std::string oldValue;  /// from memory before the write; "(mixed)" if the channels differed
  std::string newValue;  /// what the board has now; the requested value if the write failed
  bool ok = true;
  std::string why;       /// why it failed
};

//^=================== Digitizer Class
class Digitizer2Gen {
  public:
    /// Told about every setting change, so the GUI can log it. Static: set once, covers every board.
    /// Unset (the command-line tools), nothing is collected. It may be called from any thread.
    ///   title empty : one write through WriteValue(Reg), one entry (only if the value changed or
    ///                 the write failed).
    ///   title given : the end of a ChangeGroup -- every setting that differs from the start of
    ///                 the group, plus the writes that failed in it.
    using ChangeLogger = std::function<void(unsigned int serialNumber, const std::string & title,
                                            const std::vector<SettingChange> & changes)>;
    static ChangeLogger changeLogger;

    /// For a block of writes (load a file, copy, program defaults, scope start, ...): the single
    /// writes are not reported one by one; at the end the whole memory is compared with its start
    /// and the differences are reported together. Catches the raw-string writes too, as long as
    /// memory is re-read (ReadAllSettings) before the group ends. Nested groups join the outer one.
    class ChangeGroup {
      public:
        ChangeGroup(Digitizer2Gen * digi, const std::string & title) : d(digi) { if( d ) d->BeginChangeGroup(title); }
        ~ChangeGroup() { if( d ) d->EndChangeGroup(); }
        ChangeGroup(const ChangeGroup &) = delete;
        ChangeGroup & operator=(const ChangeGroup &) = delete;
      private:
        Digitizer2Gen * d;
    };
    void BeginChangeGroup(const std::string & title);
    void EndChangeGroup();

  private:
    struct SnapEntry { const Reg * reg; int index; std::string value; };
    std::vector<SnapEntry> SnapshotSettings();
    std::string MemoryValueText(const Reg & para, int ch_index);  /// "(mixed)" for a -1 that differs
    std::string WhereText(const Reg & para, int ch_index) const;
    bool WriteValueImpl(const Reg &para, std::string value, int ch_index);

    int groupDepth = 0;
    std::string groupTitle;
    std::vector<SnapEntry> groupBefore;
    std::vector<SettingChange> groupFailures;

  private:
    uint64_t handle;    
    uint64_t ep_handle; ///end point handle

    uint64_t stat_handle;

    bool isDummy;
    bool isConnected;

    unsigned int serialNumber;
    unsigned int CupVer;
    std::string  FPGAType; // look the DigitiParameter.h::PHA::DIG::FirwareType, DPP_PHA, DPP_ZLE, DPP_PSD, DPP_DAW, DPP_OPEN, and Scope
    /// FPGAType as flags, set with it (OpenDigitizer, SetDummy), so the per-call and per-hit paths
    /// (ReadData, SaveDataToFile, the raw decoder) test a bool instead of comparing strings.
    bool isPSD = false;
    bool isSupportedFw = false;   // DPP_PHA or DPP_PSD
    unsigned int FPGAVer; // for checking copy setting
    unsigned short nChannels;
    unsigned short tick2ns;
    std::string ModelName;

    /// The value WriteValue will actually send: integer parameters clamped to [min,max] and
    /// snapped to the step. Idempotent, so the typed WriteValue can compare readback against it.
    std::string ClampToRange(const char * parameter, std::string value);

    /// GetValue that reports success separately from the text, so a failed read can never be
    /// mistaken for a value (ReadValue hands back the error text as its string).
    int ReadRaw(const char * parameter, std::string & out, bool verbose);

    /// Fill each table Reg's setInRun from the board's "setinrun" attribute. A parameter with no
    /// attribute, or one the board does not answer, counts as not settable in run.
    void ReadSetInRunFlags();

    /// Why the last typed WriteValue failed, for the panels' log line. GUI thread only.
    std::string lastWriteError;

    /// How many TempSensADCn this model answers, resolved from ModelName once the board has been
    /// opened. It replaces three hand-written exclusion lists that had drifted apart -- and all
    /// three were wrong in the same way: they said a VX2745 has TempSensADC0..6 and forgot
    /// TempSensADC7, so ADC7 was read, printed and saved on every model, including the ones that
    /// do not have it. Probed on the test station, a VX2745 answers all eight (32.6 .. 42.9 C).
    int nTempSensADC;
    void ResolveModelSensors();

    void Initialization();

    uint64_t realTime[MaxNumberOfChannel];
    uint64_t deadTime[MaxNumberOfChannel];
    uint32_t triggerCount[MaxNumberOfChannel];
    uint32_t savedEventCount[MaxNumberOfChannel];
    
    unsigned short outFileIndex;
    unsigned short dataStartIdentifier;
    std::string outFileNameBase;
    char outFileName[100];
    FILE * outFile;
    uint64_t outFileSize;     /// size of the open file; 64-bit so MaxOutFileSize can be raised past 4 GB
    uint64_t FinishedOutFilesSize;
    /// True once SaveDataToFile() hit a write error (or the post-rollover fopen failed): the file
    /// is closed and every hit after is dropped by SaveDataToFile()'s null-file guard. The printf()
    /// there reaches no operator, so ReadDataThread watches this flag to warn in the DAQ log.
    bool fileWriteError;
    uint64_t droppedHitCount;

    bool acqON;

    RawDecoder rawDecoder;
    bool stopRunSeen = false;

    //all read and read/write settings
    std::string settingFileName;
    std::vector<Reg> boardSettings;
    /// ONE channel table, not 64. Everything a Reg carries -- name, type, RW flag, unit, the whole
    /// allowed-answer list -- is identical for every channel; only the value differs. The code has
    /// always assumed that (clampToRange reads channel 0's table as representative for all of
    /// them), it just paid for 64 private copies anyway: 3328 Reg copies per digitizer in the
    /// constructor, dummies included, then again on open. It also had a bug by construction -- the
    /// PSD open path refilled only slots [0, nChannels), leaving the constructor's PHA Regs in
    /// [nChannels, 64) on a PSD board.
    std::vector<Reg> chSettingTable;
    /// The per-channel half, sized to chSettingTable by SetChSettingTable().
    std::vector<std::string> chValue[MaxNumberOfChannel];
    void SetChSettingTable(const std::vector<Reg> & table);

    std::vector<Reg> LVDSSettings[4];
    Reg VGASetting[4]; 
    Reg InputDelay[16];

    std::unordered_map<std::string, int> boardMap;
    std::unordered_map<std::string, int> LVDSMap;
    std::unordered_map<std::string, int> chMap;

    /// Point every settings table and name map at one firmware's parameters. The maps are cleared
    /// first, so a PSD board cannot resolve a PHA-only name to an unrelated PSD row.
    void SetFirmwareTables(bool isPSD);

  public:
    Digitizer2Gen();
    ~Digitizer2Gen();

    unsigned int GetSerialNumber() const {return serialNumber;}
    std::string    GetFPGAType()     const {return FPGAType;}
    std::string    GetModelName()    const {return ModelName;}
    unsigned int   GetFPGAVersion()  const {return FPGAVer;}
    unsigned int   GetCupVer()       const {return CupVer;}

    void  SetDummy(unsigned int sn);
    bool  IsDummy()     const {return isDummy;}
    bool  IsConnected() const {return isConnected;}

    int  OpenDigitizer(const char * url);
    int  CloseDigitizer();

    std::string  ReadValue(const char * parameter, bool verbose = false);
    std::string  ReadValue(const Reg &para, int ch_index = -1, bool verbose = false); // read digitizer and save to memory
    bool         WriteValue(const char * parameter, std::string value, bool verbose = true); // clamps to range/step, then writes
    bool         SendToBoard(const char * parameter, std::string value, bool verbose = true); // writes as given (already clamped)
    bool         WriteValue(const Reg &para, std::string value, int ch_index = -1); // write digituzer and save to memory
    void         SendCommand(const char * parameter);
    void         SendCommand(std::string shortPara);

    int FindIndex(const Reg &para); // get index from DIGIPARA

    /// Does the board accept this parameter while acquiring? From the board's own flags.
    bool IsSetInRun(const Reg &para) const;
    /// Can this parameter be written right now? False only for a non-run parameter while the
    /// board is acquiring; the typed WriteValue refuses those without touching the board.
    bool CanWriteNow(const Reg &para) const { return isDummy || !acqON || IsSetInRun(para); }
    const std::string & GetLastWriteError() const { return lastWriteError; }
    std::string GetSettingValueFromMemory(const Reg &para, unsigned int ch_index = 0); // read from memory

    
    /// ret is passed in explicitly: a per-call status must not live in per-object storage,
    /// the DAQ and GUI threads call into this object concurrently.
    std::string ErrorMsg(const char * funcName, int ret);

    void StartACQ();
    void StopACQ();
    bool IsAcqOn() const {return acqON;}
    
    void SetDataFormat(unsigned short dataFormat); // dataFormat = namespace DataFormat

    int  ReadData();
    /// The last ReadData() returned a Raw blob holding the board's Stop Run event. Under Raw the
    /// endpoint keeps returning timeouts after it instead of CAEN_FELib_Stop, so the read loop ends
    /// on this. Read and written by the read thread only.
    bool StopRunSeen() const { return stopRunSeen; }
    int  ReadStat(); // digitizer update it every 500 msec
    /// Bounded: these are read from the GUI timer with whatever channel count the board reported.
    uint32_t GetTriggerCount(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? triggerCount[ch] : 0;}
    uint64_t GetRealTime(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? realTime[ch] : 0;}
    uint32_t GetSavedEventCount(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? savedEventCount[ch] : 0;}
    /// Running total of hits ReadData() delivered on this channel, i.e. AFTER any hardware
    /// coincidence/veto -- the board's savedEventCount counts before it. ringBuffer[ch] is pushed
    /// once per delivered hit, written by the DAQ thread only and never cleared, so this only grows.
    uint64_t GetAcceptedCount(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? ringBuffer[ch].index() : 0;}

    void Reset();
    void ProgramBoard();

    /// The board statistics -- trigger count, saved count, real/dead time -- only count with
    /// EnStatEvents on: the DPP formats read them from the stats endpoint (ReadStat), Raw from the
    /// stat events in the data. The board's default is False. It cannot change during a run
    /// (setinrun false), so a running board is left as it is. Called before every start (StartACQ,
    /// the scope) and when the scalar opens; the caller logs the result.
    enum class StatEvents { On, TurnedOn, BlockedByRun, Failed };
    StatEvents EnsureStatEvents();
    void ProgramChannels(bool testPulse = false);

    /// Whether this model answers a given environment-sensor board parameter. The one place that
    /// knows which sensors a model has; the loops that read and save board settings both
    /// ask it rather than carrying their own list. Non-sensor parameters are always true, so it
    /// is safe to apply to a whole table.
    bool IsSensorReadable(const Reg & para) const;
    /// For the settings panel, which lays out one box per ADC temperature sensor.
    int  GetNTempSensADC() const {return nTempSensADC;}

    void AdjustParameterRanges(); // adjust min/max/step based on ModelName and FPGAType
    
    unsigned short GetNChannels() const {return nChannels;}
    unsigned short GetTick2ns()     const {return tick2ns;}
    uint64_t       GetHandle()    const {return handle;}

    /// The shared channel table. Used to be GetChSettings(ch); there is no longer a per-channel
    /// table to hand out, and both callers only ever read the immutable half of it.
    const std::vector<Reg>& GetChSettingTable() const {return chSettingTable;}
    const std::vector<Reg>& GetBoardSettings() const {return boardSettings;}
    
    RingBuffer<HitSummary, RingBufferSize> ringBuffer[MaxNumberOfChannel];
    RingBuffer<TraceSnapshot, TraceRingBufferSize> traceRingBuffer;

    /// Timestamped hits for online event building. ONE ring for the whole board, not one per
    /// channel: the board already emits all channels interleaved in timestamp order
    /// (format_RAW.md:91), so splitting per channel would only force a 64-way merge.
    /// Written by ReadDataThread only — single producer, like the rings above.
    RingBuffer<LeanHit, LeanHitRingSize> hitRing;

    /// Filling hitRing is opt-in, so the DAQ pays nothing for online event building when nobody is
    /// analysing. Set by the Analyzer window's enable toggle; read on the DAQ hot path, where a
    /// relaxed load is a plain mov. Off by default: hitRing stays empty until something asks.
    std::atomic<bool> fillHitRing{false};

    /// Same idea for traceRingBuffer: only the Scope reads it, so ReadData() copies traces into it
    /// only while the Scope is running (set in Scope::StartScope, cleared in Scope::StopScope). A DAQ
    /// run in the All/OneTrace format then pays nothing for the copy (up to ~97 KB per hit).
    std::atomic<bool> fillTraceRing{false};

    Hit *hit;  // should be hit[MaxNumber], when full or stopACQ, save into file
    void OpenOutFile(std::string fileName, const char * mode = "wb"); //overwrite binary
    void CloseOutFile();
    void SaveDataToFile();
    uint64_t GetTotalFilesSize() const {return FinishedOutFilesSize + outFileSize;}
    bool     GetFileWriteError() const {return fileWriteError;}
    uint64_t GetDroppedHitCount()  const {return droppedHitCount;}
    unsigned short GetOutFileIndex() const {return outFileIndex;} // number of files = index + 1
    std::string GetOutFileName() const {return outFileName;}

    /// Look up a setting by its CAEN name in the in-memory cache, for the elog template.
    /// It never touches the hardware, so the GUI thread can call it while the DAQ runs.
    /// found is set to false when the name is not a parameter of this firmware.
    std::string GetBoardSettingByName(const std::string & name, bool * found = nullptr) const;
    std::string GetChSettingByName(const std::string & name, int ch, bool * found = nullptr) const;

    std::string GetSettingFileName() const {return settingFileName;}
    void SetSettingFileName(std::string fileName) {settingFileName = fileName;}
    void ReadAllSettings(); // read settings from digitier and save to memory
    int  SaveSettingsToFile(const char * saveFileName = NULL, bool setReadOnly = false); //Save settings from memory to text file
    int  ReadAndSaveSettingsToFile(const char * saveFileName = NULL); // ReadAllSettings + text file
    bool LoadSettingsFromFile(const char * loadFileName = NULL); // Load a file: write only what differs from memory, then re-read

    /// One line of a setting file (as SaveSettingsToFile writes it): full parameter path, RW code
    /// (RW::ReadWrite = 2 is what gets written), id (where the value lives in memory), value.
    struct SettingLine { std::string para; int rw = 0; int id = -1; std::string value; };
    struct SettingDiff { std::string para; std::string boardValue; std::string fileValue; };
    /// Parse a setting file; nothing is written or cached. False if it cannot be opened.
    static bool ReadSettingsFile(const char * fileName, std::vector<SettingLine> & lines);
    /// The file's read/write entries whose value differs from memory (which equals the board right
    /// after ReadAllSettings). Entries that have no place in memory on this board are left out.
    std::vector<SettingDiff> DiffWithSettings(const std::vector<SettingLine> & lines) const;
    /// Bring the board to the file: write only the entries DiffWithSettings() reports, in file
    /// order, then ReadAllSettings() if anything was written. Returns the number of refused writes;
    /// *nWritten gets the number of writes made.
    int  ApplySettings(const std::vector<SettingLine> & lines, int * nWritten = nullptr);
    /// Two setting strings the board treats as equal: numbers by value, within half a step when the
    /// parameter's step is given (the board stores e.g. DC offset 30 as 29.999); "A|B" source lists
    /// as sets; anything else case-insensitively.
    static bool SameSettingValue(const std::string & a, const std::string & b, double step = 0);
    /// The parameter-table step of the setting at a file id (0 if none).
    double StepForId(int id) const;
    /// Memory's value for a setting-file id; *known is false if the id has no place on this board.
    std::string CachedValueForId(int id, bool * known = nullptr) const;

};

#endif
