#ifndef  DIGITIZER_CLASS_H
#define  DIGITIZER_CLASS_H


#include <CAEN_FELib.h>
#include <atomic>
#include <cstdlib>
#include <string>
#include <unordered_map>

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
    std::vector<Reg> chSettings[MaxNumberOfChannel];
    std::vector<Reg> LVDSSettings[4];
    Reg VGASetting[4]; 
    Reg InputDelay[16];

    std::unordered_map<std::string, int> boardMap;
    std::unordered_map<std::string, int> LVDSMap;
    std::unordered_map<std::string, int> chMap;

  public:
    Digitizer2Gen();
    ~Digitizer2Gen();

    unsigned int GetSerialNumber() const {return serialNumber;}
    std::string    GetFPGAType()     const {return FPGAType;}
    std::string    GetModelName()    const {return ModelName;}
    unsigned int   GetFPGAVersion()  const {return FPGAVer;}
    unsigned int   GetCupVer()       const {return CupVer;}

    void  SetDummy(unsigned int sn, unsigned short nCh = 64, std::string fpga = "DPP_PHA");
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
    uint32_t GetTriggerCount(int ch) const {return triggerCount[ch];}
    /// Running total of hits ReadData() delivered on this channel, i.e. AFTER any hardware
    /// coincidence/veto -- the board's savedEventCount counts BEFORE it (AGENT.md §28b: a TRGIN-gated
    /// channel read 15 Hz saved for 5 Hz of data). ringBuffer[ch] is pushed once per delivered hit,
    /// written by the read thread only and never cleared, so this only grows.
    /// master:235be4e. P16a.
    uint64_t GetAcceptedCount(int ch) const {
      return (ch >= 0 && ch < MaxNumberOfChannel) ? ringBuffer[ch].index() : 0;
    }
    uint64_t GetRealTime(int ch) const {return realTime[ch];}

    void Reset();
    void ProgramBoard();
    void ProgramChannels(bool testPulse = false);

    void PrintBoardSettings();
    void PrintChannelSettings(unsigned short ch);
    void AdjustParameterRanges(); // adjust min/max/step based on ModelName and FPGAType
    
    unsigned short GetNChannels() const {return nChannels;}
    unsigned short GetTick2ns()     const {return tick2ns;}
    uint64_t       GetHandle()    const {return handle;}

    const std::vector<Reg>& GetChSettings(int ch) const {return chSettings[ch];}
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

    Hit *hit;  // should be hit[MaxNumber], when full or stopACQ, save into file
    void OpenOutFile(std::string fileName, const char * mode = "wb"); //overwrite binary
    void CloseOutFile();
    void SaveDataToFile();
    uint64_t GetFileSize() const {return outFileSize;}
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
    bool LoadSettingsFromFile(const char * loadFileName = NULL); // Load settings, write to digitizer and save to memory

};

#endif
