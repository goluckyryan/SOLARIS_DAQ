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
//#define MaxOutFileSize 20*1024*1024  //20MB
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

/// One setting change, for the change log (see Digitizer2Gen::changeLogger). master:13455f8 (P36).
/// oldValue comes from the settings memory BEFORE the write, newValue is what the memory holds
/// AFTER it -- i.e. what the board took, not what was asked for. When the write failed, newValue
/// is the requested value and ok is false with `why` naming the cause.
struct SettingChange {
  std::string para;      /// parameter name, e.g. "ChThreshold"
  std::string where;     /// "CH:5", "CH:All", "VGA:0", ... ; empty for a board setting
  std::string oldValue;  /// from memory before the write; "(mixed)" if the channels differed
  std::string newValue;  /// what the board has now; the requested value if the write failed
  bool ok = true;
  std::string why;       /// why it failed
};

/// One entry of a settings-memory snapshot: which Reg, which index of it, and the cached value.
/// The Reg is held by POINTER -- the tables are built once and never resized -- so two snapshots
/// taken across a group compare entry by entry. File scope (not nested) because the private
/// group-state members below name it before the public section where it is used.
struct SettingSnap {
  const Reg * reg;   /// the object whose value this is (per-channel copy for a CH parameter)
  const Reg * proto; /// WHICH PARAMETER, for merging runs of adjacent channels. Since P17 landed
                     /// this is always `reg` itself -- the channel table is shared, so one Reg
                     /// object IS the parameter for all 64 channels. Kept because the merge reads
                     /// it as "the parameter", and `reg` reads as "the thing whose value changed";
                     /// if they ever diverge again (per-channel metadata comes back) the merge
                     /// silently stops firing, and this field is where that is visible.
  int index;         /// channel / VGA / LVDS / group index; -1 for a board setting
  std::string value;
};

//^=================== Digitizer Class
class Digitizer2Gen {
  private:
    uint64_t handle;    
    uint64_t ep_handle; ///end point handle
    uint64_t ep_folder_handle; ///end point folder handle

    uint64_t stat_handle;
    //uint64_t stat_folder_handle;

    bool isDummy;
    bool isConnected;

    unsigned int serialNumber;
    unsigned int CupVer;
    std::string  FPGAType; // look the DigitiParameter.h::PHA::DIG::FirwareType, DPP_PHA, DPP_ZLE, DPP_PSD, DPP_DAW, DPP_OPEN, and Scope
    /// FPGAType as flags, set with it (ctor, OpenDigitizer, SetDummy), so the per-call and per-hit
    /// paths (ReadData, SaveDataToFile, the raw decoder) test a bool instead of comparing strings.
    bool isPSD = false;
    bool isSupportedFw = false;   // DPP_PHA or DPP_PSD
    unsigned int FPGAVer; // for checking copy setting
    unsigned short nChannels;
    unsigned short tick2ns;
    std::string ModelName;

    /// GetValue that reports success separately from the text, so a failed read can never be
    /// mistaken for a value: ReadValue() hands back the error text AS its string. Needed by the
    /// write verification, which must not call "Command error" a mismatch.
    /// master:6b5b8d4.
    int ReadRaw(const char * parameter, std::string & out, bool verbose);

    /// Why the last typed WriteValue failed, for the caller's log line.
    /// master:6b5b8d4.
    std::string lastWriteError;

    void Initialization();

    uint64_t realTime[MaxNumberOfChannel];
    uint64_t deadTime[MaxNumberOfChannel];
    uint64_t liveTime[MaxNumberOfChannel];
    uint32_t triggerCount[MaxNumberOfChannel];
    uint32_t savedEventCount[MaxNumberOfChannel];
    
    unsigned short outFileIndex;
    unsigned short dataStartIdentifier;
    std::string outFileNameBase;
    char outFileName[100];
    FILE * outFile;
    /// 64-bit so MaxOutFileSize can be raised past 4 GB without the size wrapping and the
    /// rollover check silently never firing (master:93a76a8). Matches FinishedOutFilesSize.
    /// If you raise MaxOutFileSize past 4 GB, read the static_assert in
    /// BrokerServer::HandleGetFileStatus -- this value crosses the broker wire as a u32.
    uint64_t outFileSize;
    uint64_t FinishedOutFilesSize;
    /// True once SaveDataToFile() hit a write error (or the post-rollover fopen failed): the file
    /// is closed and every hit after is dropped by SaveDataToFile()'s null-file guard. The printf()
    /// there reaches no operator, so ReadDataThread watches this flag to warn in the DAQ log.
    bool fileWriteError;
    uint64_t droppedHitCount;

    /// atomic, not bool: StopACQ()/StartACQ() write it from the command thread WITHOUT digiMutex
    /// (CAEN_FELib_SendCommand must not queue behind the read loop, which holds that mutex while
    /// blocked in CAEN_FELib_ReadData), while GetScalarSnapshot()/PublishScalar() read it UNDER the
    /// mutex. A plain bool made that an unguarded cross-thread write. Same reasoning as the
    /// readThreadStop/readThreadDone flags. 2026-11-09, porting master:9cbd0ae audit #2.
    std::atomic<bool> acqON;

    RawDecoder rawDecoder;

    //all read and read/write settings
    std::string settingFileName;
    std::vector<Reg> boardSettings; 
    /// ONE table of channel-parameter METADATA, plus one VALUE per channel. P17, master:a744906.
    ///
    /// This used to be `std::vector<Reg> chSettings[MaxNumberOfChannel]` -- 64 full copies of the
    /// table, each carrying its own Reg::value. Duplication was only the vehicle; the defect is
    /// that the copies can DISAGREE, because AdjustParameterRanges() writes model-specific
    /// min/max/step into the first nChannels of them only, so channels nChannels..63 keep
    /// compile-time answers the board never gave. Nothing reads those today (enumerated, all 11
    /// indexed sites are bounded by nChannels), which is why this stayed invisible: this VX2745
    /// reports 64 = MaxNumberOfChannel, so the disagreeing range is empty. A board reporting fewer
    /// channels would expose it, and a future reader indexing past nChannels gets a plausible
    /// stale answer instead of a crash. Splitting metadata from value removes the possibility.
    ///
    /// chValue[] is sized to chSettingTable by SetChSettingTable() -- never assign one without the
    /// other or the two indices stop meaning the same parameter.
    std::vector<Reg> chSettingTable;
    std::vector<std::string> chValue[MaxNumberOfChannel];
    void SetChSettingTable(const std::vector<Reg> & table);
    std::vector<Reg> LVDSSettings[4];
    Reg VGASetting[4]; 
    Reg InputDelay[16];

    /// change-log state (P36). groupDepth > 0 means single writes are folded into the group
    /// instead of being reported one by one.
    int groupDepth = 0;
    std::string groupTitle;
    std::vector<SettingSnap> groupBefore;
    std::vector<SettingChange> groupFailures;
    std::string WhereText(const Reg & para, int ch_index) const;
    std::string MemoryValueText(const Reg & para, int ch_index);
    void PushChange(const SettingChange & c);

    std::unordered_map<std::string, int> boardMap;
    std::unordered_map<std::string, int> LVDSMap;
    std::unordered_map<std::string, int> chMap;

  public:
    Digitizer2Gen();
    ~Digitizer2Gen();

    /// ---------------------------------------------------------------- change log (P36)
    /// Told about every setting change so the GUI can log it. Static: set once, covers every
    /// board. Unset (the CLI, the broker's own process, every test that does not want it) means
    /// nothing is collected and no snapshot is taken -- the writes behave exactly as before.
    /// May be called from any thread; the receiver is expected to marshal to its own.
    ///   title empty : one write through WriteValue(Reg) -- one entry, and only if the value
    ///                 actually changed or the write failed.
    ///   title given : the end of a ChangeGroup -- everything in settings memory that differs
    ///                 from where the group started, plus every write that failed inside it.
    using ChangeLogger = std::function<void(unsigned int serialNumber, const std::string & title,
                                            const std::vector<SettingChange> & changes)>;
    static ChangeLogger changeLogger;

    /// For a block of writes (load a settings file, program defaults, copy, reset, the scope's
    /// temporary settings, ...): the single writes are not reported one by one; at the end the
    /// whole settings memory is compared with its start and the differences are reported
    /// together, merged across channels. RAII, and nestable -- an inner group joins the outer.
    ///
    /// The comparison is only as honest as the memory it reads: a group must not end before the
    /// writes it covers have updated the cache. In BROKER mode the client's Digitizer2Gen is a
    /// dummy whose memory is fed by RPC, so a group opened there sees only what has been applied
    /// to this client -- see DigiManager::ReportSettingChange, which reports broker writes
    /// directly instead of by diffing.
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

    /// Report a change that this object did NOT perform through WriteValue(Reg) -- the broker
    /// client's writes go over RPC, so the answer arrives as (requested, readback, status) and
    /// there is no local write to hook. Respects an open ChangeGroup the same way a real write
    /// does: failures join it, successes are already in its diff.
    void ReportSettingChange(const Reg & para, int ch_index, const std::string & requested,
                             const std::string & readback, bool ok, const std::string & why);

    /// Write + cache, WITHOUT the change log. For a caller that is only populating the cache with
    /// a value it did not ask the board to set -- DigiManager in broker mode, which writes the
    /// read-back it got over RPC back into the local dummy. Going through WriteValue there would
    /// log every read as a change and every broker write twice.
    bool WriteValueImpl(const Reg para, std::string value, int ch_index);

    /// One settings-memory snapshot, in a fixed order so two snapshots compare entry by entry.
    /// Public for the test (tests/check_setting_changelog.cpp); nothing else should need it.
    std::vector<SettingSnap> SnapshotSettings();

    unsigned int GetSerialNumber() const {return serialNumber;}
    std::string    GetFPGAType()     const {return FPGAType;}
    std::string    GetModelName()    const {return ModelName;}
    unsigned int   GetFPGAVersion()  const {return FPGAVer;}
    unsigned int   GetCupVer()       const {return CupVer;}

    void  SetDummy(unsigned int sn, unsigned short nCh = 64, std::string fpga = "DPP_PHA",
                   std::string model = "", unsigned int cupVer = 0);
    bool  IsDummy()     const {return isDummy;}
    bool  IsConnected() const {return isConnected;}

    int  OpenDigitizer(const char * url);
    int  CloseDigitizer();

    uint64_t    GetHandle(const char * parameter);
    uint64_t    GetParentHandle(uint64_t handle);
    std::string GetPath(uint64_t handle);

    /// status, when given, receives the CAEN return code of this one call. Like ErrorMsg(), it is
    /// an out-parameter and not a member: a per-call status must not live in per-object storage.
    std::string  ReadValue(const char * parameter, bool verbose = false, int * status = nullptr);
    std::string  ReadValue(const Reg para, int ch_index = -1, bool verbose = false, int * status = nullptr); // read digitizer and save to memory
    bool         WriteValue(const char * parameter, std::string value, bool verbose = true);
    /// The value WriteValue will actually send: integer parameters clamped to [min,max] and
    /// snapped to the parameter's own step. Idempotent, so the typed WriteValue can clamp once
    /// and then compare the board's read-back against exactly that string. Public so the broker's
    /// path handler can NAME a clamp instead of mis-attributing it. master:6b5b8d4 (P31).
    std::string ClampToRange(const char * parameter, std::string value);
    bool         WriteValue(const Reg para, std::string value, int ch_index = -1); // write digituzer and save to memory
    /// The board write itself, for a value already clamped to range and step.
    bool         SendToBoard(const char * parameter, std::string value, bool verbose = true);
    /// Does the board's read-back mean the same setting as what was written? Public so the
    /// broker's path-based handler can use it too -- a bare != would cry wolf on every
    /// "1.0" vs "1" and "0xFF" vs "255". master:6b5b8d4 (P32).
    static bool  SameSetting(const Reg & para, const std::string & wrote, const std::string & back);
    /// Resolve the Reg for a full path and compare. False only when the parameter is known AND
    /// the read-back means something else; an unknown path falls back to an exact compare.
    bool         SameSettingForPath(const char * parameter, const std::string & wrote,
                                    const std::string & back) const;
    /// Compare two strings when no Reg exists to say what kind they are -- accept anything that
    /// agrees numerically or as a token set, so an unknown path can never cause a false mismatch.
    static bool  UnknowableMeansSame(const std::string & wrote, const std::string & back);
    /// Why the last typed WriteValue() failed (empty on success). The path overload does not set
    /// it -- it has no Reg to name the cause by.
    const std::string & GetLastWriteError() const { return lastWriteError; }
    void         SendCommand(const char * parameter);
    void         SendCommand(std::string shortPara);

    int FindIndex(const Reg para); // get index from DIGIPARA
    std::string GetSettingValueFromMemory(const Reg para, unsigned int ch_index = 0); // read from memory

    /// Bulk cache dump for the broker: every cached parameter as (full FELib path, value),
    /// using exactly the path form GetFullPara() produces so a client can feed the pairs
    /// straight back into SetSettingValueFromPath(). Memory only -- no hardware reads.
    void DumpSettingsCache(std::vector<std::pair<std::string, std::string>> & out) const;
    /// Store a value into the memory cache by full FELib path (the inverse lookup of the dump).
    /// This is how a broker client keeps its dummy's cache in step with server-side writes.
    bool SetSettingValueFromPath(const std::string & path, const std::string & value);

    
    /// ret is passed in explicitly: a per-call status must not live in per-object storage,
    /// the DAQ and GUI threads call into this object concurrently.
    std::string ErrorMsg(const char * funcName, int ret);

    /// Turn the board's EnStatEvents on if it is off. The board default is False and nothing else
    /// on the start path sets it, so every statistic reads zero until someone turns it on -- see
    /// the definition for what "every statistic" means on THIS branch (it is not every readout).
    /// Returns what it found so the caller logs it: a silent no-op is the failure mode here.
    enum class StatEvents { On, TurnedOn, BlockedByRun, Failed };
    StatEvents EnsureStatEvents();

    /// Pull every parameter's "setinrun" attribute off the board, once, at open. It is device-tree
    /// metadata -- static for the session -- so it is NOT re-read per write. ~0.2 ms per parameter
    /// because FELib answers attributes from its own local copy of the tree.
    void ReadSetInRunFlags();
    /// Can this parameter be written right now? True unless we are acquiring AND the board says it
    /// is not settable in run. A dummy is never run-locked: it has no board to refuse it.
    bool CanWriteNow(const Reg &para) const { return isDummy || !acqON.load(std::memory_order_relaxed)
                                                || IsSetInRun(para); }
    /// The flag lives on the board's table entry; the Reg a caller passes is usually a global
    /// PHA::/PSD:: definition carrying only the name. So look it up by name, do not read the
    /// argument's own copy. master:3168f7c.
    bool IsSetInRun(const Reg &para) const;
    /// Device-tree path -> the board's table entry, or null. This is what lets a PATH-only write
    /// (the broker handler, the CLI) see setinrun and the answer type.
    const Reg * RegForPath(const char * parameter) const;

    void StartACQ();
    void StopACQ();
    bool IsAcqOn() const {return acqON;}
    
    void SetDataFormat(unsigned short dataFormat); // dataFormat = namespace DataFormat

    int  ReadData();
    int  ReadStat(); // digitizer update it every 500 msec
    void PrintStat();
    /// Bounded: the caller's channel count comes from the board (GetNChannels), which is
    /// not guaranteed to agree with MaxNumberOfChannel. master:a744906 bounded these three
    /// and ADDED GetSavedEventCount; P41 took only that commit's digiSettingsPanel.cpp
    /// half, so this file stayed at the merge-base (659de59) unbounded form until now.
    /// master's comment says "read from the GUI timer" -- true on master, where ReadStat
    /// feeds the Inquiry tab. Here ReadStat has no GUI caller: these three are reached only
    /// from Aux/test.cpp, tests/probeStat.cpp and tests/probe_stat_endpoint.cpp. So the
    /// bound is defensive parity with master, not a live overflow on this branch -- every
    /// current caller loops ch < GetNChannels(), and no VX2745 reports more than 64.
    uint32_t GetTriggerCount(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? triggerCount[ch] : 0;}
    /// Running total of hits ReadData() delivered on this channel, i.e. AFTER any hardware
    /// coincidence/veto -- the board's savedEventCount counts BEFORE it (AGENT.md §28b: a TRGIN-gated
    /// channel read 15 Hz saved for 5 Hz of data). ringBuffer[ch] is pushed once per delivered hit,
    /// written by the read thread only and never cleared, so this only grows.
    /// master:235be4e. P16a.
    uint64_t GetAcceptedCount(int ch) const {
      return (ch >= 0 && ch < MaxNumberOfChannel) ? ringBuffer[ch].index() : 0;
    }
    uint64_t GetRealTime(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? realTime[ch] : 0;}
    /// Board-side saved-event count, read from the statistics endpoint. Counts BEFORE any
    /// hardware coincidence/veto -- see GetAcceptedCount above. master:a744906; needed by
    /// tests/probeStat.cpp, which is the only consumer of ReadStat() on this branch.
    uint32_t GetSavedEventCount(int ch) const {return (ch >= 0 && ch < MaxNumberOfChannel) ? savedEventCount[ch] : 0;}

    void Reset();
    void ProgramBoard();
    void ProgramChannels(bool testPulse = false);

    void PrintBoardSettings();
    void PrintChannelSettings(unsigned short ch);
    void AdjustParameterRanges(); // adjust min/max/step based on ModelName and FPGAType
    
    unsigned short GetNChannels() const {return nChannels;}
    unsigned short GetTick2ns()     const {return tick2ns;}
    uint64_t       GetHandle()    const {return handle;}

    /// The single channel-parameter table. Named for what it is (a table, not a channel) so a
    /// caller cannot ask for "channel N's table" and get a stale copy -- that request no longer
    /// has a meaning to answer. Every former GetChSettings(ch) call site passes the literal 0.
    const std::vector<Reg>& GetChSettingTable() const {return chSettingTable;}
    /// The cached value of one channel parameter, or "" out of range. The bounded accessor so
    /// callers outside this class do not re-derive the two-index guard every time.
    std::string GetChValue(int ch, int index) const {
      if( ch < 0 || ch >= MaxNumberOfChannel || index < 0 || index >= (int) chValue[ch].size() )
        return std::string();
      return chValue[ch][index];
    }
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

    /// Raw: the blob carrying the board's Stop Run event is the last thing the endpoint delivers for
    /// a run, and it never returns CAEN_FELib_Stop after it. The read loops break on this instead of
    /// running into StopACQ's drain cap and recording the run as truncated (master:d1236b7).
    bool stopRunSeen = false;

    Hit *hit;  // should be hit[MaxNumber], when full or stopACQ, save into file
    void OpenOutFile(std::string fileName, const char * mode = "wb"); //overwrite binary
    void CloseOutFile();
    void SaveDataToFile();
    uint64_t GetFileSize() const {return outFileSize;}
    uint64_t GetTotalFilesSize() const {return FinishedOutFilesSize + outFileSize;}
    bool     GetFileWriteError() const {return fileWriteError;}
    bool     StopRunSeen() const {return stopRunSeen;}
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
    bool LoadSettingsFromFile(const char * loadFileName = NULL, int * nRefused = nullptr); // Load a file: write only what differs from memory, then re-read

    /// ------------------------------------------------------------ the setting file as data
    /// One line of a setting file, in the exact shape SaveSettingsToFile() writes: full parameter
    /// path, RW code, id (where the value lives in this class's memory), value.
    struct SettingLine { std::string para; int rw = 0; int id = -1; std::string value; };
    /// A file entry whose value is not what the board reports. `id` and `index` are kept, not just
    /// the path: a write is made as (table entry, index) so it goes through the normal path --
    /// read-back, change log, and the setinrun refusal that says why the board would not take it.
    /// master (033f4c3) writes by the path string, which has none of those three here.
    struct SettingDiff { std::string para; int id = -1; int index = -1; std::string boardValue; std::string fileValue; };

    /// Parse a setting file. Nothing is read from or written to a board; false if it cannot open.
    static bool ReadSettingsFile(const char * fileName, std::vector<SettingLine> & lines);
    /// The file's read/write entries whose value differs from memory. Entries with no place in
    /// memory on this board are left out: a file from a bigger or different model is not a list of
    /// differences, it is a file from a bigger or different model.
    std::vector<SettingDiff> DiffWithSettings(const std::vector<SettingLine> & lines) const;
    /// Bring the board to the file: write only what DiffWithSettings() reports. Returns the number
    /// of refused writes; *nWritten gets the number of writes attempted.
    int  ApplySettings(const std::vector<SettingLine> & lines, int * nWritten = nullptr);
    /// Two setting strings the board treats as equal: numbers by value (within half a step when the
    /// parameter has one -- the board stores DC offset 30 as 29.999), "A | B" source lists as sets,
    /// anything else case-insensitively.
    static bool SameSettingValue(const std::string & a, const std::string & b, double step = 0);
    /// The setting table a file id points at, with the index its path carries (channel for a CH
    /// setting, LVDS lane, VGA/Delay slot; -1 for a board parameter). Null where this board has no
    /// such setting -- which is also how CachedValueForId() and StepForId() know to say "unknown".
    const Reg * RegForId(int id, int * index = nullptr) const;
    double StepForId(int id) const;
    std::string CachedValueForId(int id, bool * known = nullptr) const;

};

#endif
