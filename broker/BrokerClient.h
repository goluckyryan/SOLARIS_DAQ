#ifndef BROKER_CLIENT_H
#define BROKER_CLIENT_H

#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "BrokerProtocol.h"
#include "macro.h"
#include "ClassDigitizer2Gen.h"  // for HitSummary, TraceSnapshot, RingBuffer, MaxNumberOfChannel etc.

class BrokerClient {
public:
  BrokerClient();
  ~BrokerClient();

  int  Connect(const std::string& cmdEndpoint = DEFAULT_CMD_ENDPOINT_CLIENT,
               const std::string& pubEndpoint = DEFAULT_PUB_ENDPOINT_CLIENT);
  void Disconnect();
  bool IsConnected() const { return connected; }

  /// Is a broker actually answering on this REQ endpoint? One REQ_PING / RSP_PONG round trip.
  ///
  /// Reuses Connect()+Ping() rather than opening its own sockets: Connect() with an empty
  /// pubEndpoint is already the command-only 1 s-timeout probe path (see its comment), and
  /// zmq_connect on TCP is lazy -- it returns 0 against a dead broker -- so the Ping() is what
  /// actually decides. Keep that pairing here rather than trusting Connect()'s return.
  ///
  /// This is the ONLY authority on broker mode. programSettings.txt field 15 is not: it is a
  /// CACHE of the last successful probe, written when the settings dialog is saved, so it goes
  /// stale the moment anyone starts or stops the broker by hand. GUI/main.cpp used to trust that
  /// field to decide whether to take the DAQ lock, which is wrong in both directions: broker up
  /// but field 0 -> the GUI takes a lock it does not need, and a leftover lock file then refuses
  /// to open it; broker down but field 1 -> the GUI skips the lock, MainWindow's own probe then
  /// falls back to standalone, and two standalone instances can open the same board.
  ///
  /// Qt-free by construction (no Qt types, and zmq.h is only needed by the .cpp), so main.cpp
  /// can call it before QApplication exists and broker/Makefile can compile this TU with plain
  /// g++ and no Qt include path.
  static bool Probe(const std::string& cmdEndpoint){
    BrokerClient probe;
    const bool ok = (probe.Connect(cmdEndpoint, std::string()) == 0) && probe.Ping();
    probe.Disconnect();
    return ok;
  }

  int  OpenDigitizer(const std::string& url);   // returns digi index or -1
  void CloseDigitizer(int index);
  int  GetNumDigitizers();

  struct DigiInfo {
    bool     isConnected;
    uint32_t serialNumber; // 32-bit: Digitizer2Gen::GetSerialNumber() no longer fits in 16
    std::string modelName;
    std::string fpgaType;
    uint16_t nChannels;
    uint16_t tick2ns;
    uint32_t fpgaVersion;
    uint32_t cupVersion;
  };
  std::vector<DigiInfo> ListDigitizers();
  DigiInfo GetDigiInfo(int index);

  //=== Parameter access
  std::string ReadValue(int digiIndex, const std::string& parameter);
  bool WriteValue(int digiIndex, const std::string& parameter, const std::string& value);
  void SendCommand(int digiIndex, const std::string& command);

  //=== Acquisition control
  void StartACQ(int digiIndex, int dataFormat, bool saveData,
                const std::string& fileNameBase = "");
  /// Blocks until the daemon's own drain wait is over, so it is the slowest request here -- see
  /// the timeout handling at its definition. Returns the serial numbers the daemon could not drain
  /// inside its cap, "/"-joined, empty when every board came in on time.
  std::string StopACQ(int digiIndex);
  struct ACQStatus {
    int nDigi;
    bool acqOn[MaxNumberOfDigitizer];
  };
  ACQStatus GetACQStatus();

  //=== File control
  void SetDataFormat(int digiIndex, int format);
  void OpenFile(int digiIndex, const std::string& fileName);
  void CloseFile(int digiIndex);
  void SetSaveData(int digiIndex, bool onOff);
  struct FileStatus {
    uint64_t totalFileSize;
    uint32_t currentFileSize;
    /// appended to RSP_FILE_STATUS for the elog template's <Bd:NumberOfFile> and <Bd:FileName>.
    /// stay at these defaults when talking to a broker that predates the two fields.
    uint16_t    fileIndex = 0;   // number of files = fileIndex + 1
    std::string fileName;
  };
  FileStatus GetFileStatus(int digiIndex);

  //=== Settings
  /// Pull the server's full settings cache. Returns (path, value) pairs; the caller applies
  /// them to its local dummy cache. Empty on error.
  std::vector<std::pair<std::string, std::string>> ReadAllSettings(int digiIndex);
  void SaveSettingsFile(int digiIndex, const std::string& fileName = "");
  /// false = the broker REFUSED (or the reply was malformed); see GetLastError(). Was void, so
  /// a refused load was indistinguishable from a successful one by every caller. LOAD-SILENT.
  bool LoadSettingsFile(int digiIndex, const std::string& fileName = "");

  //=== Lifecycle
  bool Ping();
  void Shutdown();

  //=== Subscription data (populated by background SUB thread)
  struct ScalarData {
    uint32_t serialNumber;
    uint8_t  nChannels;
    uint32_t trgRate[MaxNumberOfChannel];
    uint64_t savedCount[MaxNumberOfChannel];
    float    acceptRate[MaxNumberOfChannel];
    uint64_t realTime[MaxNumberOfChannel];
    uint64_t totalFileSize;
    bool     acqOn;
    // Board status (updated by scalar broadcast)
    uint32_t ledStatus;
    uint32_t acqStatus;
    uint32_t tempADC[8];
  };

  // Heap-allocated buffers (ring buffers + traces are ~67 MB total)
  ScalarData scalarData[MaxNumberOfDigitizer];
  std::mutex scalarMutex;

  struct SubData {
    RingBuffer<HitSummary, RingBufferSize> ringBuffer[MaxNumberOfDigitizer][MaxNumberOfChannel];
    RingBuffer<TraceSnapshot, TraceRingBufferSize> traceRingBuffer[MaxNumberOfDigitizer];
  };
  std::unique_ptr<SubData> sub;  // allocated in constructor

  // Convenience accessors
  RingBuffer<HitSummary, RingBufferSize>& GetRingBuffer(int digi, int ch) { return sub->ringBuffer[digi][ch]; }
  RingBuffer<TraceSnapshot, TraceRingBufferSize>& GetTraceRingBuffer(int digi) { return sub->traceRingBuffer[digi]; }

  // Callbacks for subscription events (optional)
  std::function<void(int digiIndex)>                   onScalarUpdate;
  std::function<void(int digiIndex, int nHits)>        onHitSummary;
  std::function<void(int digiIndex)>                   onTraceSnapshot;
  std::function<void(StatusEvent event, int digiIndex)> onStatusChange;
  std::function<void(const std::string& msg)>          onLogMessage;
  /// A parameter changed on the server (any client wrote it). Apply to the local cache and
  /// refresh the UI. Called on the subscription thread -- queue to the GUI thread yourself.
  std::function<void(int digiIndex, const std::string& path, const std::string& value)> onParamChanged;

  std::string GetLastError() const { return lastError; }

private:
  void* zmqCtx;
  void* zmqReq;
  void* zmqSub;

  bool connected;
  std::string lastError;

  /// The socket timeout chosen by Connect() (ping/probe is short, a real connection is not), kept
  /// so a single request can borrow a longer one and put the default back. See StopACQ.
  int reqTimeoutMs = 5000;
  void SetRecvTimeout(int ms);

  // Subscription thread
  std::thread subThread;
  std::atomic<bool> subThreadStop;
  void SubscriptionLoop();

  // REQ/REP helpers
  std::vector<uint8_t> SendRequest(const std::vector<uint8_t>& request);
  bool CheckOK(const std::vector<uint8_t>& response);
  std::string ExtractValue(const std::vector<uint8_t>& response);
};

#endif // BROKER_CLIENT_H
