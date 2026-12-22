#include "BrokerServer.h"

#include <zmq.h>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <algorithm>

BrokerServer::BrokerServer() {
  zmqCtx = zmq_ctx_new();
  zmqRep = nullptr;
  zmqPub = nullptr;

  cmdEndpoint = DEFAULT_CMD_ENDPOINT_SERVER;
  pubEndpoint = DEFAULT_PUB_ENDPOINT_SERVER;
  scalarIntervalSec = DEFAULT_SCALAR_INTERVAL_SEC;

  nDigi = 0;
  running = false;
  scalarThreadStop = false;

  for (int i = 0; i < MaxNumberOfDigitizer; i++) {
    digi[i] = nullptr;
    readThreadStop[i] = false;
    readThreadDone[i] = true;   /// no thread running yet -> nothing to wait for
    lastFileWarn[i] = std::chrono::steady_clock::time_point{};  /// warn on first failure
    isSaveData[i] = false;
    dataFormat[i] = DataFormat::Minimum;
    lastPublishedTraceIndex[i] = 0;
    oldAcceptedTimeNs[i] = 0;
    for (int ch = 0; ch < MaxNumberOfChannel; ch++) {
      oldTimeStamp[i][ch] = 0;
      oldSavedCount[i][ch] = 0;
      lastPublishedIndex[i][ch] = 0;
      oldAcceptedCount[i][ch] = 0;
    }
  }
}

BrokerServer::~BrokerServer() {
  Stop();
  CloseAllDigitizers();
  if (zmqRep) zmq_close(zmqRep);
  if (zmqPub) zmq_close(zmqPub);
  if (zmqCtx) zmq_ctx_destroy(zmqCtx);
}

void BrokerServer::SetCommandEndpoint(const std::string& ep) { cmdEndpoint = ep; }
void BrokerServer::SetPublishEndpoint(const std::string& ep) { pubEndpoint = ep; }
void BrokerServer::SetScalarInterval(float sec) { scalarIntervalSec = sec; }

int BrokerServer::Start() {
  zmqRep = zmq_socket(zmqCtx, ZMQ_REP);
  if (!zmqRep) { printf("ERROR: cannot create REP socket\n"); return -1; }

  zmqPub = zmq_socket(zmqCtx, ZMQ_PUB);
  if (!zmqPub) { printf("ERROR: cannot create PUB socket\n"); return -1; }

  if (zmq_bind(zmqRep, cmdEndpoint.c_str()) != 0) {
    printf("ERROR: cannot bind REP to %s: %s\n", cmdEndpoint.c_str(), zmq_strerror(errno));
    return -1;
  }
  printf("Command socket bound to %s\n", cmdEndpoint.c_str());

  if (zmq_bind(zmqPub, pubEndpoint.c_str()) != 0) {
    printf("ERROR: cannot bind PUB to %s: %s\n", pubEndpoint.c_str(), zmq_strerror(errno));
    return -1;
  }
  printf("Publish socket bound to %s\n", pubEndpoint.c_str());

  return 0;
}

void BrokerServer::Run() {
  running = true;

  // Start scalar broadcast thread
  scalarThreadStop = false;
  scalarThread = std::thread(&BrokerServer::ScalarBroadcastLoop, this);

  printf("Broker running. Waiting for commands...\n");

  zmq_pollitem_t items[1];
  items[0] = { zmqRep, 0, ZMQ_POLLIN, 0 };

  while (running) {
    int rc = zmq_poll(items, 1, 500); // 500ms timeout
    if (rc < 0) {
      if (errno == EINTR) continue;
      printf("ERROR: zmq_poll failed: %s\n", zmq_strerror(errno));
      break;
    }

    if (items[0].revents & ZMQ_POLLIN) {
      zmq_msg_t msg;
      zmq_msg_init(&msg);
      int size = zmq_msg_recv(&msg, zmqRep, 0);
      if (size >= 2) {
        HandleMessage(static_cast<const uint8_t*>(zmq_msg_data(&msg)),
                      static_cast<size_t>(size));
      } else {
        SendError("message too short");
      }
      zmq_msg_close(&msg);
    }
  }

  // Stop scalar thread
  scalarThreadStop = true;
  if (scalarThread.joinable()) scalarThread.join();

  // Stop all read threads
  for (int i = 0; i < nDigi; i++) {
    readThreadStop[i] = true;
    if (readThread[i].joinable()) readThread[i].join();
  }

  printf("Broker stopped.\n");
}

void BrokerServer::Stop() {
  running = false;
}

//^============================================ Digitizer management

int BrokerServer::OpenDigitizer(const std::string& url) {
  // Already open? Return the existing slot. A duplicate CAEN_FELib_Open of the same board is what
  // wedged the first handle (comm error -15 flood, then the scalar-thread crash). Exact-string
  // match: dig2://host and dig2://host:port are treated as different URLs.
  for (int i = 0; i < nDigi; i++) {
    if (digi[i] && digiUrl[i] == url) {
      printf("Digitizer %d already open at %s, reusing it\n", i, url.c_str());
      return i;
    }
  }

  // Find a free slot (reuse closed slots first)
  int idx = -1;
  for (int i = 0; i < nDigi; i++) {
    if (digi[i] == nullptr) { idx = i; break; }
  }
  if (idx < 0) {
    if (nDigi >= MaxNumberOfDigitizer) {
      printf("ERROR: max digitizers (%d) reached\n", MaxNumberOfDigitizer);
      return -1;
    }
    idx = nDigi;
  }
  digi[idx] = new Digitizer2Gen();
  int ret = digi[idx]->OpenDigitizer(url.c_str());

  if (ret != CAEN_FELib_Success) {
    printf("ERROR: failed to open digitizer at %s\n", url.c_str());
    delete digi[idx];
    digi[idx] = nullptr;
    return -1;
  }

  digiUrl[idx] = url;
  nDigi++;
  printf("Opened digitizer %d: SN=%d, Model=%s, FPGA=%s, %d channels\n",
         idx, digi[idx]->GetSerialNumber(),
         digi[idx]->GetModelName().c_str(),
         digi[idx]->GetFPGAType().c_str(),
         digi[idx]->GetNChannels());

  PublishStatusChange(EVT_DIGI_OPENED, idx);
  return idx;
}

void BrokerServer::CloseDigitizer(int index) {
  if (index < 0 || index >= nDigi || !digi[index]) return;

  // Stop read thread if running
  readThreadStop[index] = true;
  if (readThread[index].joinable()) readThread[index].join();

  {
    std::lock_guard<std::mutex> lock(digiMutex[index]);
    digi[index]->CloseDigitizer();
    delete digi[index];
    digi[index] = nullptr;
    digiUrl[index].clear();
  }

  PublishStatusChange(EVT_DIGI_CLOSED, index);

  // Compact: shrink nDigi if trailing slots are empty
  while (nDigi > 0 && digi[nDigi - 1] == nullptr) nDigi--;
}

void BrokerServer::CloseAllDigitizers() {
  for (int i = 0; i < nDigi; i++) {
    CloseDigitizer(i);
  }
}

//^============================================ Command dispatch

void BrokerServer::HandleMessage(const uint8_t* data, size_t len) {
  size_t off = 0;
  uint8_t msgType = UnpackHeader(data, off);

  switch (msgType) {
    case REQ_PING:              HandlePing(); break;
    case REQ_OPEN_DIGI:         HandleOpenDigi(data, len); break;
    case REQ_CLOSE_DIGI:        HandleCloseDigi(data, len); break;
    case REQ_LIST_DIGI:         HandleListDigi(); break;
    case REQ_GET_DIGI_INFO:     HandleGetDigiInfo(data, len); break;
    case REQ_READ_VALUE:        HandleReadValue(data, len); break;
    case REQ_WRITE_VALUE:       HandleWriteValue(data, len); break;
    case REQ_SEND_COMMAND:      HandleSendCommand(data, len); break;
    case REQ_START_ACQ:         HandleStartACQ(data, len); break;
    case REQ_STOP_ACQ:          HandleStopACQ(data, len); break;
    case REQ_SET_DATA_FORMAT:   HandleSetDataFormat(data, len); break;
    case REQ_GET_ACQ_STATUS:    HandleGetACQStatus(); break;
    case REQ_OPEN_FILE:         HandleOpenFile(data, len); break;
    case REQ_CLOSE_FILE:        HandleCloseFile(data, len); break;
    case REQ_SET_SAVE_DATA:     HandleSetSaveData(data, len); break;
    case REQ_GET_FILE_STATUS:   HandleGetFileStatus(data, len); break;
    case REQ_READ_ALL_SETTINGS: HandleReadAllSettings(data, len); break;
    case REQ_SAVE_SETTINGS_FILE:HandleSaveSettingsFile(data, len); break;
    case REQ_LOAD_SETTINGS_FILE:HandleLoadSettingsFile(data, len); break;
    case REQ_SHUTDOWN:          HandleShutdown(); break;
    default:
      SendError("unknown message type: " + std::to_string(msgType));
      break;
  }
}

//^============================================ Response helpers

void BrokerServer::SendReply(const std::vector<uint8_t>& buf) {
  zmq_send(zmqRep, buf.data(), buf.size(), 0);
}

void BrokerServer::SendOK() {
  SendReply(PackOK());
}

void BrokerServer::SendError(const std::string& msg) {
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_ERROR);
  PackString(buf, msg);
  SendReply(buf);
  printf("ERROR: %s\n", msg.c_str());
}

void BrokerServer::SendValue(const std::string& value) {
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_VALUE);
  PackString(buf, value);
  SendReply(buf);
}

//^============================================ Command handlers

void BrokerServer::HandlePing() {
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_PONG);
  SendReply(buf);
}

void BrokerServer::HandleOpenDigi(const uint8_t* data, size_t len) {
  size_t off = 2; // skip header
  if (off >= len) { SendError("REQ_OPEN_DIGI: missing url"); return; }
  std::string url = UnpackString(data, off);

  int idx = OpenDigitizer(url);
  if (idx < 0) {
    SendError("failed to open digitizer at " + url);
  } else {
    std::vector<uint8_t> buf;
    PackHeader(buf, RSP_OK);
    PackU8(buf, static_cast<uint8_t>(idx));
    SendReply(buf);
  }
}

void BrokerServer::HandleCloseDigi(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_CLOSE_DIGI: missing index"); return; }
  uint8_t idx = UnpackU8(data, off);

  if (idx >= nDigi || !digi[idx]) {
    SendError("invalid digitizer index: " + std::to_string(idx));
    return;
  }
  CloseDigitizer(idx);
  SendOK();
}

void BrokerServer::HandleListDigi() {
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_DIGI_LIST);
  PackU8(buf, static_cast<uint8_t>(nDigi));
  for (int i = 0; i < nDigi; i++) {
    if (digi[i] && digi[i]->IsConnected()) {
      PackU8(buf, 1); // connected
      PackU32(buf, digi[i]->GetSerialNumber());
      PackString(buf, digi[i]->GetModelName());
      PackString(buf, digi[i]->GetFPGAType());
      PackU16(buf, digi[i]->GetNChannels());
    } else {
      PackU8(buf, 0); // not connected
      PackU32(buf, 0); // serial number
      PackString(buf, "");
      PackString(buf, "");
      PackU16(buf, 0);
    }
  }
  SendReply(buf);
}

void BrokerServer::HandleGetDigiInfo(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_GET_DIGI_INFO: missing index"); return; }
  uint8_t idx = UnpackU8(data, off);
  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_DIGI_INFO);
  PackU32(buf, digi[idx]->GetSerialNumber());
  PackString(buf, digi[idx]->GetModelName());
  PackString(buf, digi[idx]->GetFPGAType());
  PackU16(buf, digi[idx]->GetNChannels());
  PackU16(buf, digi[idx]->GetTick2ns());
  PackU32(buf, digi[idx]->GetFPGAVersion());
  PackU32(buf, digi[idx]->GetCupVer());
  SendReply(buf);
}

void BrokerServer::HandleReadValue(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_READ_VALUE: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  std::string param = UnpackString(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  int status = CAEN_FELib_GenericError;
  std::string val = digi[idx]->ReadValue(param.c_str(), false, &status);
  if (status != CAEN_FELib_Success) {
    SendError("ReadValue failed for " + param);
  } else {
    SendValue(val);
  }
}

void BrokerServer::HandleWriteValue(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_WRITE_VALUE: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  std::string param = UnpackString(data, off);
  std::string value = UnpackString(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  bool ok = digi[idx]->WriteValue(param.c_str(), value);
  if (ok) {
    // Read back so the broadcast carries what the hardware actually took (FELib can adjust,
    // e.g. the VX2730 tick scaling). ReadValue reports failure in-band ("not connected"/error
    // text), so use the status out-param: a wildcard write path (/ch/0..63/par/X) is not
    // readable, and broadcasting that error string would poison every client's cache. On any
    // read failure fall back to the value the caller wrote.
    int rbStatus = -1;
    std::string readback = digi[idx]->ReadValue(param.c_str(), false, &rbStatus);
    bool rbOk = (rbStatus == CAEN_FELib_Success) && !readback.empty() && readback != "not connected";
    PublishParamChanged(idx, param, rbOk ? readback : value);
    /// Verify, don't just report. Until now the read-back was read and thrown away: the reply was
    /// SendOK() on every branch, so a board that stored something else -- a clamp, an adjust, a
    /// write that went to a different register than the client named -- answered "OK" and the
    /// client's cache and the caller's script both believed it. This is the same failure as the
    /// silent clamp this bench's hardest rule is about, one layer up: OK meant "the call returned",
    /// never "the board has this value".
    ///
    /// Only a READABLE path can fail this. rbOk is the gate, deliberately: a wildcard path
    /// (/ch/0..63/par/X) is write-only on the board and reads back "Command error", and calling
    /// that a mismatch would report a failure for every bulk write. master does the equivalent by
    /// verifying a range one index at a time (master:6b5b8d4); a path handler has no Reg to know
    /// the range, so it verifies what it can read and stays silent about what it cannot.
    ///
    /// The compare is SameSettingForPath, not !=: the board rewrites format ("50" vs "50.000000",
    /// "0xFF" vs "255"), case, and the order of a multi-select, so a bare != rejects writes that
    /// worked. AGENT.md §13f READBACK-CASE.
    if (rbOk && !digi[idx]->SameSettingForPath(param.c_str(), value, readback)) {
      // Broadcast above already carried the board's real value, so every client cache is correct;
      // it is this one caller that must not be told "OK".
      //
      // Name the clamp if that is what happened. The path overload clamps internally, so a
      // mismatch here is often not the board disagreeing with a sent value -- it is our own
      // ClampToRange having rewritten the request (write TestPulsePeriod 1 -> step 8 -> 0). The
      // message must say that, or "board has 0" reads like a hardware fault.
      const std::string sent = digi[idx]->ClampToRange(param.c_str(), value);
      std::string why;
      if (sent != value)
        why = "clamped to " + sent + " by the parameter's range/step, so the board cannot hold "
            + value;
      else
        why = "board reports " + readback;
      printf("ReadbackMismatch|%d|%-45s| asked %s, sent %s, board has %s\n",
             digi[idx]->GetSerialNumber(), param.c_str(), value.c_str(), sent.c_str(),
             readback.c_str());
      SendError("WriteValue not applied for " + param + ": asked " + value + ", " + why);
      return;
    }
    SendOK();
  } else {
    SendError("WriteValue failed for " + param + " = " + value);
  }
}

void BrokerServer::HandleSendCommand(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_SEND_COMMAND: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  std::string cmd = UnpackString(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  digi[idx]->SendCommand(cmd.c_str());
  // A Reset rewrites every parameter without going through WriteValue; no per-parameter
  // broadcast is possible, so flag the whole board dirty and let clients re-fetch.
  if (cmd == "/cmd/Reset") PublishStatusChange(EVT_SETTINGS_DIRTY, idx);
  SendOK();
}

void BrokerServer::HandleStartACQ(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_START_ACQ: missing data"); return; }

  uint8_t idx = UnpackU8(data, off);
  uint8_t dataFormat = UnpackU8(data, off);
  uint8_t saveData = UnpackU8(data, off);
  std::string fileNameBase;
  if (off < len) fileNameBase = UnpackString(data, off);

  /// Counted for the log line only: see the note at the bottom of this function.
  int nStarted = 0, nSkippedBusy = 0;

  int startIdx = 0, endIdx = nDigi;
  if (idx != ALL_DIGITIZERS) {
    if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }
    startIdx = idx;
    endIdx = idx + 1;
  }

  for (int i = startIdx; i < endIdx; i++) {
    if (!digi[i] || !digi[i]->IsConnected()) continue;

    std::lock_guard<std::mutex> lock(digiMutex[i]);

    /// A START on a board that is already acquiring must not be processed at all.
    /// Without this the read-thread assignment below is a SECOND live std::thread
    /// written over a joinable one, and std::thread's assignment operator calls
    /// std::terminate() on a joinable target: the whole broker dies, taking every
    /// other digitizer's run with it. Reproduced on the live VX2745 SN 32575
    /// 2026-12-09 -- two `start 0 1` in a row, broker log ends at
    /// "terminate called without an active exception", `status` then reports
    /// "0 digitizer(s)". The guard also stops the save path from re-entering
    /// OpenOutFile("wb"), which would truncate the running run's own first file.
    /// acqON is atomic for exactly this: it is written outside digiMutex by
    /// Start/StopACQ and read here. See ClassDigitizer2Gen.h.
    if (digi[i]->IsAcqOn()) {
      PublishLog("Digi-" + std::to_string(digi[i]->GetSerialNumber()) +
                 " is already acquiring; START ignored.");
      nSkippedBusy++;
      continue;
    }

    digi[i]->SetDataFormat(dataFormat);
    this->dataFormat[i] = dataFormat;

    if (saveData && !fileNameBase.empty()) {
      std::string fn = fileNameBase + "_" + std::to_string(i) +
                       "_" + std::to_string(digi[i]->GetSerialNumber());
      digi[i]->OpenOutFile(fn);
    }

    isSaveData[i] = (saveData != 0);
    digi[i]->StartACQ();

    // Reset ring buffer tracking
    for (int ch = 0; ch < MaxNumberOfChannel; ch++) {
      lastPublishedIndex[i][ch] = digi[i]->ringBuffer[ch].index();
      oldTimeStamp[i][ch] = 0;
      oldSavedCount[i][ch] = 0;
      oldAcceptedCount[i][ch] = 0;
    }
    /// First scalar tick of the run only takes the baseline; a rate needs two points.
    oldAcceptedTimeNs[i] = 0;
    lastPublishedTraceIndex[i] = digi[i]->traceRingBuffer.index();

    // Start read thread
    // Arm both flags before starting: done must not read true from the previous run while this
    // one is already looping.
    readThreadStop[i] = false;
    readThreadDone[i] = false;
    readThread[i] = std::thread(&BrokerServer::ReadDataLoop, this, i);
    nStarted++;
  }

  scalarCountdown = 0; // trigger immediate scalar broadcast
  PublishStatusChange(EVT_ACQ_STARTED, idx);
  /// Only claim a start if one actually happened. The already-acquiring guard above turns a
  /// duplicate START into a no-op, and an unconditional "ACQ started" would then be a lie that
  /// is indistinguishable from a real one on the DAQ log -- the same class of bug as a digitizer
  /// `OK` that means "accepted", not "set". EVT_ACQ_STARTED is still published either way: clients
  /// resync their cached ACQ state from it, which is exactly what a rejected START needs too.
  if (nStarted == 0 && nSkippedBusy > 0)
    PublishLog("START ignored: already acquiring.");
  else
    PublishLog("ACQ started");
  SendOK();
}

void BrokerServer::HandleStopACQ(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_STOP_ACQ: missing data"); return; }

  uint8_t idx = UnpackU8(data, off);

  int startIdx = 0, endIdx = nDigi;
  if (idx != ALL_DIGITIZERS) {
    if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }
    startIdx = idx;
    endIdx = idx + 1;
  }

  /// Boards whose read thread was still draining at the cap, by serial number. Reported back to
  /// the client below: this daemon owns the run's out files, so only it knows whose tail is in
  /// question, and a client that cannot ask has no way to annotate the run record (elog,
  /// RunTimeStamp) with what it did not witness.
  std::string lateDrain;

  for (int i = startIdx; i < endIdx; i++) {
    if (!digi[i] || !digi[i]->IsConnected()) continue;

    // Signal read thread to stop, then stop ACQ
    // StopACQ sends CAEN commands that interrupt the blocking ReadData call
    // Call WITHOUT mutex so it can interrupt immediately (CAEN commands are thread-safe)
    readThreadStop[i] = true;
    digi[i]->StopACQ();

    // Read thread should exit quickly now (ReadData returns CAEN_FELib_Stop).
    /// Bounded wait, ported from master:9cbd0ae audit #2 and re-implemented: this branch uses
    /// std::thread, which has no timed join, and detach() is unsafe here (ReadDataLoop touches
    /// this/digi[]/the open run file, which we are about to close and possibly delete). So past
    /// the deadline we WARN and then keep waiting -- which is also what master's fix actually
    /// does, since its second wait() after the timeout is unbounded.
    if (readThread[i].joinable()) {
      if( !WaitForReadThreadDone(readThreadDone[i], DrainTimeoutMs) ){
        printf("WARNING: Digi-%d either not responsive or not drained after %d sec; still waiting.\n",
               digi[i]->GetSerialNumber(), DrainTimeoutMs / 1000);
        PublishLog("<font style=\"color: red;\"><b>Digi-" + std::to_string(digi[i]->GetSerialNumber()) +
                   " either not responsive or not drained after " + std::to_string(DrainTimeoutMs / 1000) +
                   " sec.</b></font>");
        if (lateDrain.empty()) lateDrain = std::to_string(digi[i]->GetSerialNumber());
        else lateDrain += "/" + std::to_string(digi[i]->GetSerialNumber());
      }
      readThread[i].join();
    }

    // Close file if saving
    if (isSaveData[i]) {
      std::lock_guard<std::mutex> lock(digiMutex[i]);
      digi[i]->CloseOutFile();
      isSaveData[i] = false;
    }
  }

  PublishStatusChange(EVT_ACQ_STOPPED, idx);
  PublishLog("ACQ stopped");
  /// RSP_OK, plus the late boards when there were any. See PackOK() for why a note and not a type.
  SendReply(PackOK(lateDrain));
}

void BrokerServer::HandleSetDataFormat(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_SET_DATA_FORMAT: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  uint8_t fmt = UnpackU8(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  digi[idx]->SetDataFormat(fmt);
  SendOK();
}

void BrokerServer::HandleGetACQStatus() {
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_ACQ_STATUS);
  PackU8(buf, static_cast<uint8_t>(nDigi));
  for (int i = 0; i < nDigi; i++) {
    if (digi[i] && digi[i]->IsConnected()) {
      PackU8(buf, digi[i]->IsAcqOn() ? 1 : 0);
    } else {
      PackU8(buf, 0);
    }
  }
  SendReply(buf);
}

void BrokerServer::HandleOpenFile(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_OPEN_FILE: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  std::string fileName = UnpackString(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  digi[idx]->OpenOutFile(fileName);
  PublishStatusChange(EVT_FILE_OPENED, idx);
  SendOK();
}

void BrokerServer::HandleCloseFile(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_CLOSE_FILE: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  digi[idx]->CloseOutFile();
  isSaveData[idx] = false;
  PublishStatusChange(EVT_FILE_CLOSED, idx);
  SendOK();
}

void BrokerServer::HandleSetSaveData(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_SET_SAVE_DATA: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  uint8_t onOff = UnpackU8(data, off);

  if (idx >= nDigi) { SendError("invalid digi index"); return; }
  isSaveData[idx] = (onOff != 0);
  SendOK();
}

void BrokerServer::HandleGetFileStatus(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_GET_FILE_STATUS: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_FILE_STATUS);
  PackU64(buf, digi[idx]->GetTotalFilesSize());
  /// GetFileSize() is now 64-bit (master:93a76a8) but stays a u32 ON THE WIRE: widening this field
  /// in place would make an older client misparse every byte AFTER it -- there is no protocol
  /// version to negotiate, and the append-only note below only protects NEW trailing fields.
  /// The value fits today because OpenOutFile() uses "wb" (so ftell starts at 0) and the rollover
  /// check caps growth at MaxOutFileSize. That is an INVARIANT, not a coincidence, so it is pinned
  /// here: raise MaxOutFileSize past 4 GB and this stops compiling instead of truncating silently.
  static_assert(MaxOutFileSize < (1ULL << 32),
                "MaxOutFileSize no longer fits the u32 currentFileSize wire field -- widen the "
                "field to PackU64 AND update BrokerClient::GetFileStatus's UnpackU32 in the same "
                "commit, and remember old clients will misparse");
  PackU32(buf, (uint32_t) digi[idx]->GetFileSize());
  /// appended for the GUI's elog template. Older clients stop reading after currentFileSize,
  /// so adding them at the end does not break them.
  PackU16(buf, digi[idx]->GetOutFileIndex());
  PackString(buf, digi[idx]->GetOutFileName());
  SendReply(buf);
}

void BrokerServer::HandleReadAllSettings(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_READ_ALL_SETTINGS: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  digi[idx]->ReadAllSettings();

  // The point of the request is to refill the CALLER's cache, so send the values back.
  // ReadAllSettings() just pulled every parameter from hardware into the server's Reg
  // vectors; DumpSettingsCache() exports them as (path, value) pairs.
  std::vector<std::pair<std::string, std::string>> dump;
  digi[idx]->DumpSettingsCache(dump);

  std::vector<uint8_t> buf;
  PackHeader(buf, RSP_SETTINGS);
  PackU32(buf, static_cast<uint32_t>(dump.size()));
  for (const auto& kv : dump) {
    PackString(buf, kv.first);
    PackString(buf, kv.second);
  }
  SendReply(buf);
}

void BrokerServer::HandleSaveSettingsFile(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_SAVE_SETTINGS_FILE: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  std::string fileName = UnpackString(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  int ret = digi[idx]->SaveSettingsToFile(fileName.empty() ? nullptr : fileName.c_str());
  if (ret == 0) {
    SendOK();
  } else {
    SendError("SaveSettingsToFile failed");
  }
}

void BrokerServer::HandleLoadSettingsFile(const uint8_t* data, size_t len) {
  size_t off = 2;
  if (off >= len) { SendError("REQ_LOAD_SETTINGS_FILE: missing data"); return; }
  uint8_t idx = UnpackU8(data, off);
  std::string fileName = UnpackString(data, off);

  if (idx >= nDigi || !digi[idx]) { SendError("invalid digi index"); return; }

  std::lock_guard<std::mutex> lock(digiMutex[idx]);
  /// The count goes into the error string, because the client's only channel for a refused load is
  /// this string and "LoadSettingsFromFile failed" does not distinguish the file it could not read
  /// from a board that said no to part of it. DigiManager::LoadSettings surfaces it as `why`, and the
  /// panel shows that to the operator.
  int refused = 0;
  bool ok = digi[idx]->LoadSettingsFromFile(fileName.empty() ? nullptr : fileName.c_str(), &refused);
  if (ok) {
    PublishStatusChange(EVT_SETTINGS_DIRTY, idx);   // bulk change -> clients re-fetch
    SendOK();
  } else {
    SendError(refused > 0 ? "LoadSettingsFromFile: board refused " + std::to_string(refused)
                            + " setting(s)"
                          : "LoadSettingsFromFile failed");
  }
}

void BrokerServer::HandleShutdown() {
  printf("Shutdown requested by client.\n");
  SendOK();
  Stop();
}

//^============================================ Background workers

void BrokerServer::ReadDataLoop(int digiIndex) {
  /// Out-of-range checked BEFORE arming the guard: arming with a bad index would set another
  /// digitizer's flag and leave this caller's WaitForReadThreadDone() hanging forever.
  if (digiIndex < 0 || digiIndex >= MaxNumberOfDigitizer) return;

  /// Set on EVERY exit -- break, exception unwinding, or the fall-through -- so a caller waiting
  /// on it can never hang because this thread left the wrong way.
  struct DoneGuard {
    std::atomic<bool> & f;
    ~DoneGuard(){ f.store(true, std::memory_order_release); }
  } doneGuard{readThreadDone[digiIndex]};

  /// Same as DigiManager's standalone reader: this daemon loop is the only thing standing between
  /// the board's buffer and an overflow, on every client's run at once.
  SetReadThreadPriority();

  printf("ReadDataLoop started for digi %d (SN=%d)\n",
         digiIndex, digi[digiIndex]->GetSerialNumber());

  while (!readThreadStop[digiIndex]) {
    int ret;
    {
      std::lock_guard<std::mutex> lock(digiMutex[digiIndex]);
      ret = digi[digiIndex]->ReadData();

      if (ret == CAEN_FELib_Success && isSaveData[digiIndex]) {
        digi[digiIndex]->SaveDataToFile();
      }
    }

    /// A saving run whose file is gone must say so (master:9cbd0ae audit #3, re-homed: master's
    /// warning lived in ReadDataThread, which this branch never instantiates).
    /// Outside digiMutex and before the Stop break -- see the note in core/macro.h. PublishLog
    /// reaches every subscribed client (the CLI prints it as [BROKER] ...; the GUI forwards it to
    /// the DAQ log), so this is the operator-visible channel in daemon mode.
    if (isSaveData[digiIndex] && digi[digiIndex]->GetFileWriteError()
        && FileWarnDue(lastFileWarn[digiIndex])) {
      PublishLog(FileWarnText(digi[digiIndex]->GetSerialNumber(),
                              digi[digiIndex]->GetOutFileName(),
                              digi[digiIndex]->GetDroppedHitCount()));
    }

    /// Raw: end the loop on the blob carrying the board's Stop Run event -- see the same check in
    /// core/DigiManager.cpp's standalone loop, and master:d1236b7. In the broker this matters twice
    /// as much: the client's `stop` waits for this thread to join, so a loop that keeps spinning on
    /// an endpoint with nothing left to give holds StopACQ's drain cap on every Raw run.
    if (digi[digiIndex]->StopRunSeen()) {
      PublishLog("Digi-" + std::to_string(digi[digiIndex]->GetSerialNumber())
                 + " Stop Run event received.");
      digi[digiIndex]->hit->ClearTrace();
      break;
    }

    if (ret == CAEN_FELib_Stop) {
      digi[digiIndex]->hit->ClearTrace();
      break;
    }

    // Always yield so ScalarBroadcastLoop and command handlers can acquire the mutex
    // With DataFormat::ALL (waveforms), need more time for trace publishing
    std::this_thread::sleep_for(std::chrono::milliseconds(
      dataFormat[digiIndex] == DataFormat::ALL || dataFormat[digiIndex] == DataFormat::OneTrace ? 2 : 1));
    std::this_thread::yield();
  }

  printf("ReadDataLoop stopped for digi %d\n", digiIndex);
}

void BrokerServer::ScalarBroadcastLoop() {
  printf("ScalarBroadcastLoop started (scalar=%.1fs, hits=100ms, traces=500ms)\n", scalarIntervalSec);

  scalarCountdown = 0;
  int traceCountdown = 0;

  while (!scalarThreadStop) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (scalarThreadStop) break;

    scalarCountdown--;
    traceCountdown--;

    for (int i = 0; i < nDigi; i++) {
      if (!digi[i] || !digi[i]->IsConnected()) continue;

      // Scalar + board status: every scalarIntervalSec (e.g., 2 seconds)
      if (scalarCountdown <= 0) {
        PublishScalar(i);
      }

      if (digi[i]->IsAcqOn()) {
        // Hit summaries: every 100ms (fast for histograms)
        PublishHitSummaries(i);

        // Traces: every 500ms, only when data format includes waveforms
        if (traceCountdown <= 0 &&
            (dataFormat[i] == DataFormat::ALL || dataFormat[i] == DataFormat::OneTrace)) {
          PublishTraceSnapshot(i);
        }
      }
    }

    if (scalarCountdown <= 0) {
      scalarCountdown = static_cast<int>(scalarIntervalSec * 10);
    }
    if (traceCountdown <= 0) {
      traceCountdown = 5; // 5 ticks × 100ms = 500ms
    }
  }

  printf("ScalarBroadcastLoop stopped.\n");
}

//^============================================ Publish helpers

/// Digitizer2Gen::ReadValue() reports failure IN BAND: it returns "not connected" or ErrorMsg()
/// text when the board drops off the network (see the comm-error flood in the 17:28 crash).
/// std::stoul on that text throws; this runs on the ScalarBroadcastLoop std::thread, where an
/// escaping exception is std::terminate() -- the whole broker dies, every client loses the board.
/// Same reasoning as DigiManager.cpp's ParseCounter(): parse without throwing, garbage = 0.
static uint64_t ParseOrZero(const std::string & s) {
  if( s.empty() ) return 0;
  errno = 0;
  char * end = nullptr;
  unsigned long long v = strtoull(s.c_str(), &end, 10);
  if( end == s.c_str() || errno == ERANGE ) return 0;  // no digits consumed, or overflow
  return v;
}

void BrokerServer::PublishScalar(int digiIndex) {
  int nCh = std::min((int)digi[digiIndex]->GetNChannels(), (int)MaxNumberOfChannel);

  /// Host clock, once per publish. The accepted count advances when a hit is DELIVERED, so its
  /// denominator must be host time, not the board's ChannelRealtime snapshot.
  const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  const int64_t acceptedBaseNs = oldAcceptedTimeNs[digiIndex];

  std::vector<uint8_t> buf;
  PackHeader(buf, PUB_SCALAR);
  PackU8(buf, static_cast<uint8_t>(digiIndex));
  PackU32(buf, digi[digiIndex]->GetSerialNumber());
  PackU8(buf, static_cast<uint8_t>(nCh));

  // Read per-channel scalars — lock/unlock per channel to minimize mutex hold time
  for (int ch = 0; ch < nCh; ch++) {
    std::string timeStr, rateStr, countStr;
    {
      std::lock_guard<std::mutex> lock(digiMutex[digiIndex]);
      timeStr  = digi[digiIndex]->ReadValue(PHA::CH::ChannelRealtime, ch);
      rateStr  = digi[digiIndex]->ReadValue(PHA::CH::SelfTrgRate, ch);
      countStr = digi[digiIndex]->ReadValue(PHA::CH::ChannelSavedCount, ch);
    }

    uint32_t trgRate = 0;
    uint64_t realTime = 0;
    uint64_t savedCount = 0;
    float acceptRate = 0.0f;

    trgRate    = (uint32_t)ParseOrZero(rateStr);
    realTime   = ParseOrZero(timeStr);
    savedCount = ParseOrZero(countStr);

    if (digi[digiIndex]->GetModelName() == "VX2730") { realTime /= 4; }

    /// Accepted = hits this process's read thread delivered, AFTER the hardware coincidence.
    /// Same helper the GUI's standalone path calls, so the two modes cannot disagree -- the
    /// formula lives in core/macro.h once. master:235be4e had one process and needed no such rule.
    const unsigned long long accepted = digi[digiIndex]->GetAcceptedCount(ch);
    acceptRate = static_cast<float>(
        AcceptRateFromDelta(accepted, oldAcceptedCount[digiIndex][ch], nowNs, acceptedBaseNs));

    oldTimeStamp[digiIndex][ch] = realTime;
    oldSavedCount[digiIndex][ch] = savedCount;
    oldAcceptedCount[digiIndex][ch] = accepted;

    PackU32(buf, trgRate);
    PackU64(buf, savedCount);
    PackFloat(buf, acceptRate);
    PackU64(buf, realTime);
  }

  oldAcceptedTimeNs[digiIndex] = nowNs;   /// baseline for the next tick, AFTER all channels read it

  // Footer + board status — brief lock
  {
    std::lock_guard<std::mutex> lock(digiMutex[digiIndex]);
    PackU64(buf, digi[digiIndex]->GetTotalFilesSize());
    PackU8(buf, digi[digiIndex]->IsAcqOn() ? 1 : 0);

    std::string ledStr = digi[digiIndex]->ReadValue(PHA::DIG::LED_status);
    std::string acqStr = digi[digiIndex]->ReadValue(PHA::DIG::ACQ_status);
    PackU32(buf, (uint32_t)ParseOrZero(ledStr));
    PackU32(buf, (uint32_t)ParseOrZero(acqStr));
    for (int i = 0; i < 8; i++) {
      std::string tempStr = (i < (int)PHA::DIG::TempSensADC.size())
                          ? digi[digiIndex]->ReadValue(PHA::DIG::TempSensADC[i]) : "";
      PackU32(buf, (uint32_t)ParseOrZero(tempStr));
    }
  }

  {
    std::lock_guard<std::mutex> lock(pubSendMutex);
    zmq_send(zmqPub, buf.data(), buf.size(), 0);
  }
}

void BrokerServer::PublishHitSummaries(int digiIndex) {
  int nCh = std::min((int)digi[digiIndex]->GetNChannels(), (int)MaxNumberOfChannel);

  // Collect new hits from ring buffers
  std::vector<uint8_t> buf;
  PackHeader(buf, PUB_HIT_SUMMARY);
  PackU8(buf, static_cast<uint8_t>(digiIndex));

  // Reserve space for nHits count
  size_t nHitsPos = buf.size();
  PackU16(buf, 0); // placeholder

  uint16_t nHits = 0;

  for (int ch = 0; ch < nCh; ch++) {
    unsigned long currentIdx = digi[digiIndex]->ringBuffer[ch].index();
    unsigned long lastIdx = lastPublishedIndex[digiIndex][ch];

    if (currentIdx <= lastIdx) continue;

    // Limit to last RingBufferSize entries if we fell behind
    if (currentIdx - lastIdx > RingBufferSize) {
      lastIdx = currentIdx - RingBufferSize;
    }

    // Batch at most 1000 hits per channel per publish
    unsigned long count = std::min(currentIdx - lastIdx, (unsigned long)1000);
    unsigned long startIdx = currentIdx - count;

    for (unsigned long j = startIdx; j < currentIdx; j++) {
      HitSummary hs = digi[digiIndex]->ringBuffer[ch].at(j);
      PackU8(buf, static_cast<uint8_t>(ch));
      PackU16(buf, hs.energy);
      PackU16(buf, hs.energy_short);
      nHits++;
    }

    lastPublishedIndex[digiIndex][ch] = currentIdx;
  }

  if (nHits == 0) return; // nothing to publish

  // Patch nHits count
  buf[nHitsPos]     = static_cast<uint8_t>(nHits & 0xFF);
  buf[nHitsPos + 1] = static_cast<uint8_t>((nHits >> 8) & 0xFF);

  {
    std::lock_guard<std::mutex> lock(pubSendMutex);
    zmq_send(zmqPub, buf.data(), buf.size(), 0);
  }
}

void BrokerServer::PublishTraceSnapshot(int digiIndex) {
  unsigned long currentIdx = digi[digiIndex]->traceRingBuffer.index();
  if (currentIdx <= lastPublishedTraceIndex[digiIndex]) return;

  // Get the latest trace
  const TraceSnapshot& ts = digi[digiIndex]->traceRingBuffer.at(currentIdx - 1);
  if (ts.traceLenght == 0) return;

  std::vector<uint8_t> buf;
  PackHeader(buf, PUB_TRACE);
  PackU8(buf, static_cast<uint8_t>(digiIndex));
  // channel info from the hit
  PackU8(buf, digi[digiIndex]->hit ? digi[digiIndex]->hit->channel : 0);
  PackU32(buf, static_cast<uint32_t>(ts.traceLenght));

  // Analog probes
  for (int p = 0; p < 2; p++) {
    for (size_t s = 0; s < ts.traceLenght; s++) {
      PackU32(buf, static_cast<uint32_t>(ts.analog_probes[p][s]));
    }
  }
  // Digital probes
  for (int p = 0; p < 4; p++) {
    buf.insert(buf.end(), ts.digital_probes[p], ts.digital_probes[p] + ts.traceLenght);
  }

  lastPublishedTraceIndex[digiIndex] = currentIdx;
  {
    std::lock_guard<std::mutex> lock(pubSendMutex);
    zmq_send(zmqPub, buf.data(), buf.size(), 0);
  }
}

void BrokerServer::PublishStatusChange(StatusEvent event, uint8_t digiIndex) {
  if (!zmqPub) return;
  std::vector<uint8_t> buf;
  PackHeader(buf, PUB_STATUS_CHANGE);
  PackU8(buf, static_cast<uint8_t>(event));
  PackU8(buf, digiIndex);
  {
    std::lock_guard<std::mutex> lock(pubSendMutex);
    zmq_send(zmqPub, buf.data(), buf.size(), 0);
  }
}

void BrokerServer::PublishLog(const std::string& msg) {
  if (!zmqPub) return;
  std::vector<uint8_t> buf;
  PackHeader(buf, PUB_LOG_MESSAGE);
  PackString(buf, msg);
  {
    std::lock_guard<std::mutex> lock(pubSendMutex);
    zmq_send(zmqPub, buf.data(), buf.size(), 0);
  }
}

/// One parameter changed on the hardware -- broadcast so every client's local cache follows.
/// Emitted from the REQ thread (any client's write, including the CLI's), which is exactly the
/// case where the OTHER clients' caches would otherwise go stale under their settings panels.
void BrokerServer::PublishParamChanged(uint8_t digiIndex, const std::string& path, const std::string& value) {
  if (!zmqPub) return;
  std::vector<uint8_t> buf;
  PackHeader(buf, PUB_PARAM_CHANGED);
  PackU8(buf, digiIndex);
  PackString(buf, path);
  PackString(buf, value);
  std::lock_guard<std::mutex> lock(pubSendMutex);
  zmq_send(zmqPub, buf.data(), buf.size(), 0);
}
