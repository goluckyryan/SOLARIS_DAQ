#ifndef BROKER_SERVER_H
#define BROKER_SERVER_H

#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <cstdint>

#include "BrokerProtocol.h"
#include "macro.h"
#include "ClassDigitizer2Gen.h"

class BrokerServer {
public:
  BrokerServer();
  ~BrokerServer();

  void SetCommandEndpoint(const std::string& endpoint);
  void SetPublishEndpoint(const std::string& endpoint);
  void SetScalarInterval(float seconds);

  int  Start();   // bind sockets
  void Run();     // blocking main loop
  void Stop();    // signal all threads to stop

  // Open/close digitizers before or during Run()
  int  OpenDigitizer(const std::string& url);
  void CloseDigitizer(int index);
  void CloseAllDigitizers();

  int  GetNumDigitizers() const { return nDigi; }

private:
  // ZMQ
  void* zmqCtx;
  void* zmqRep;  // REQ/REP command socket
  void* zmqPub;  // PUB broadcast socket

  std::string cmdEndpoint;
  std::string pubEndpoint;

  // Digitizers
  Digitizer2Gen* digi[MaxNumberOfDigitizer];
  /// The URL each slot was opened with. FELib lets a second CAEN_FELib_Open() of the same board
  /// succeed, and the two handles then fight: the 17:28 crash started exactly that way (a second
  /// `open dig2://192.168.0.100` while the board was already open -> the FIRST handle's reads all
  /// returned comm error -15, and the scalar loop fed that text to std::stoul). OpenDigitizer()
  /// now returns the existing index instead of double-opening.
  std::string digiUrl[MaxNumberOfDigitizer];
  int nDigi;
  std::mutex digiMutex[MaxNumberOfDigitizer];
  /// zmq sockets are not thread-safe: the REQ thread (per-client writes) and the scalar
  /// broadcast thread both send on zmqPub.
  std::mutex pubSendMutex;

  // Acquisition threads (one per digitizer)
  std::thread readThread[MaxNumberOfDigitizer];
  std::atomic<bool> readThreadStop[MaxNumberOfDigitizer];
  /// Set by ReadDataLoop() on every exit, so StopACQ/CloseDigitizer can bound their wait without
  /// detaching. See WaitForReadThreadDone() in core/macro.h.
  std::atomic<bool> readThreadDone[MaxNumberOfDigitizer];
  /// Throttle for the file-open/write-failure warning raised in ReadDataLoop(). That thread only.
  /// Epoch-initialised in the ctor so the first failure warns at once.
  std::chrono::steady_clock::time_point lastFileWarn[MaxNumberOfDigitizer];
  bool isSaveData[MaxNumberOfDigitizer];
  int  dataFormat[MaxNumberOfDigitizer]; // current data format per digitizer

  // Scalar broadcast thread
  std::thread scalarThread;
  std::atomic<bool> scalarThreadStop;
  std::atomic<int>  scalarCountdown;
  float scalarIntervalSec;

  // For the elog's <SavedCount>/<Realtime>: the board counters, still transmitted in PUB_SCALAR.
  // NOT the accept rate any more -- see below. master:235be4e keeps these for exactly this reason.
  uint64_t oldTimeStamp[MaxNumberOfDigitizer][MaxNumberOfChannel];
  uint64_t oldSavedCount[MaxNumberOfDigitizer][MaxNumberOfChannel];

  /// Accept rate, computed from hits the read thread DELIVERED (Digitizer2Gen::GetAcceptedCount),
  /// not from the board's ChannelSavedCount -- that counter is incremented BEFORE the hardware
  /// coincidence, so a TRGIN-gated channel reports a rate of events it never accepted.
  /// AGENT.md §28b measured 15 Hz "saved" against 5 Hz of actual data. P16a, master:235be4e.
  ///
  /// Computed HERE rather than in the GUI: in broker mode the GUI's digi[] is a SetDummy placeholder
  /// whose ring never fills (DigiManager.cpp:62), and the client ring is capped by HIT-CAP
  /// (PublishHitSummaries batches min(gap,1000) hits/ch/publish and advances the cursor past the
  /// rest) -- a GUI-side rate would read a permanent 0, or under-count above 10 kHz/ch. Both wrong
  /// answers are plausible-looking, which is worse than an obvious one.
  uint64_t oldAcceptedCount[MaxNumberOfDigitizer][MaxNumberOfChannel];
  int64_t  oldAcceptedTimeNs[MaxNumberOfDigitizer];  /// host steady_clock, one per board; 0 = no baseline

  // For hit summary publishing
  unsigned long lastPublishedIndex[MaxNumberOfDigitizer][MaxNumberOfChannel];
  unsigned long lastPublishedTraceIndex[MaxNumberOfDigitizer];

  std::atomic<bool> running;

  // Command dispatch
  void HandleMessage(const uint8_t* data, size_t len);

  // Command handlers
  void HandlePing();
  void HandleOpenDigi(const uint8_t* data, size_t len);
  void HandleCloseDigi(const uint8_t* data, size_t len);
  void HandleListDigi();
  void HandleGetDigiInfo(const uint8_t* data, size_t len);
  void HandleReadValue(const uint8_t* data, size_t len);
  void HandleWriteValue(const uint8_t* data, size_t len);
  void HandleSendCommand(const uint8_t* data, size_t len);
  void HandleStartACQ(const uint8_t* data, size_t len);
  void HandleStopACQ(const uint8_t* data, size_t len);
  void HandleSetDataFormat(const uint8_t* data, size_t len);
  void HandleGetACQStatus();
  void HandleOpenFile(const uint8_t* data, size_t len);
  void HandleCloseFile(const uint8_t* data, size_t len);
  void HandleSetSaveData(const uint8_t* data, size_t len);
  void HandleGetFileStatus(const uint8_t* data, size_t len);
  void HandleReadAllSettings(const uint8_t* data, size_t len);
  void HandleSaveSettingsFile(const uint8_t* data, size_t len);
  void HandleLoadSettingsFile(const uint8_t* data, size_t len);
  void HandleShutdown();

  // Background workers
  void ReadDataLoop(int digiIndex);
  void ScalarBroadcastLoop();

  // Response helpers
  void SendReply(const std::vector<uint8_t>& buf);
  void SendOK();
  void SendError(const std::string& msg);
  void SendValue(const std::string& value);

  // Publish helpers
  void PublishScalar(int digiIndex);
  void PublishHitSummaries(int digiIndex);
  void PublishTraceSnapshot(int digiIndex);
  void PublishStatusChange(StatusEvent event, uint8_t digiIndex);
  void PublishParamChanged(uint8_t digiIndex, const std::string& path, const std::string& value);
  void PublishLog(const std::string& msg);
};

#endif // BROKER_SERVER_H
