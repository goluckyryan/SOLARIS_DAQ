#include "DigiManager.h"

#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <chrono>

DigiManager::DigiManager(Mode mode) : mode(mode), nDigi(0), client(nullptr) {
  for (int i = 0; i < MaxNumberOfDigitizer; i++) {
    digi[i] = nullptr;
    readThreadStop[i] = false;
    readThreadDone[i] = true;   /// no thread running yet -> nothing to wait for
    lastFileWarn[i] = std::chrono::steady_clock::time_point{};  /// warn on first failure
    isSaveData[i] = false;
  }
  if (mode == Mode::Broker) {
    client = new BrokerClient();
  }
}

DigiManager::~DigiManager() {
  CloseAll();
  if (client) {
    delete client;
    client = nullptr;
  }
}

//============================================ Connection (broker mode)
int DigiManager::Connect(const std::string& cmdEndpoint, const std::string& pubEndpoint) {
  if (mode != Mode::Broker || !client) return -1;
  int ret = client->Connect(cmdEndpoint, pubEndpoint);
  if (ret != 0) return ret;

  // Forward broker callbacks
  client->onScalarUpdate  = [this](int i) { if (onScalarUpdate)  onScalarUpdate(i); };
  client->onHitSummary    = [this](int i, int n) { if (onHitSummary) onHitSummary(i, n); };
  client->onTraceSnapshot = [this](int i) { if (onTraceSnapshot) onTraceSnapshot(i); };
  client->onLogMessage    = [this](const std::string& m) { if (onLogMessage) onLogMessage(m); };
  client->onStatusChange  = [this](StatusEvent e, int i) { if (onStatusChange) onStatusChange(e, i); };
  client->onParamChanged  = [this](int i, const std::string& path, const std::string& value) {
    if (onParamChanged) onParamChanged(i, path, value);
  };

  // Sync existing digitizers from broker
  auto list = client->ListDigitizers();
  nDigi = (int)list.size();
  for (int i = 0; i < nDigi; i++) {
    if (!list[i].isConnected) continue;

    infoCache[i].serialNumber = list[i].serialNumber;
    infoCache[i].modelName    = list[i].modelName;
    infoCache[i].fpgaType     = list[i].fpgaType;
    infoCache[i].nChannels    = list[i].nChannels;
    infoCache[i].isConnected  = true;
    infoCache[i].isDummy      = false;
    RefreshDigiInfo(i);  // get tick2ns, fpgaVersion, cupVersion

    // Create a local dummy Digitizer2Gen for UI construction
    // Set correct channel count and FPGA type to match the real digitizer
    digi[i] = new Digitizer2Gen();
    digi[i]->SetDummy(infoCache[i].serialNumber, infoCache[i].nChannels, infoCache[i].fpgaType,
                      infoCache[i].modelName, infoCache[i].cupVersion);
  }

  return 0;
}

void DigiManager::Disconnect() {
  if (mode != Mode::Broker || !client) return;
  // Clean up local dummies
  for (int i = 0; i < nDigi; i++) {
    if (digi[i]) { delete digi[i]; digi[i] = nullptr; }
  }
  client->Disconnect();
  nDigi = 0;
}

//============================================ Digitizer lifecycle
int DigiManager::OpenDigitizer(const std::string& url) {
  if (mode == Mode::Standalone) {
    if (nDigi >= MaxNumberOfDigitizer) return -1;
    int idx = nDigi;
    digi[idx] = new Digitizer2Gen();
    digi[idx]->OpenDigitizer(url.c_str());
    if (!digi[idx]->IsConnected()) {
      digi[idx]->SetDummy(idx);
    }
    nDigi++;
    return idx;

  } else { // Broker
    if (!client || !client->IsConnected()) return -1;
    int idx = client->OpenDigitizer(url);
    if (idx >= 0) {
      nDigi = std::max(nDigi, idx + 1);
      RefreshDigiInfo(idx);
      // Create local dummy for UI construction (settings panel, etc.)
      if (!digi[idx]) {
        digi[idx] = new Digitizer2Gen();
        digi[idx]->SetDummy(infoCache[idx].serialNumber, infoCache[idx].nChannels, infoCache[idx].fpgaType,
                            infoCache[idx].modelName, infoCache[idx].cupVersion);
      }
    }
    return idx;
  }
}

void DigiManager::CloseDigitizer(int index) {
  if (index < 0 || index >= nDigi) return;

  if (mode == Mode::Standalone) {
    if (digi[index]) {
      // Stop read thread if running
      if (readThread[index].joinable()) {
        readThreadStop[index] = true;
        if( !WaitForReadThreadDone(readThreadDone[index], 10000) ){
          if (onLogMessage) {
            onLogMessage("Digi-" + std::to_string(digi[index]->GetSerialNumber())
                         + " <font style=\"color: red;\"><b>Close: read thread not drained "
                           "after 10 sec; still waiting.</b></font>");
          }
        }
        readThread[index].join();
      }
      /// Only once the read thread is joined is it safe to flush the run file. Closing mid-run used
      /// to leave it open: the tail sitting in the stdio buffer was lost and the file never got its
      /// read-only bit. This path is reachable because StartACQ()/AutoRun() never disable
      /// bnCloseDigitizers, so Close is live during a run. CloseOutFile() is a no-op when no file
      /// is open and is safe to call twice.
      digi[index]->CloseOutFile();
      digi[index]->CloseDigitizer();
      delete digi[index];
      digi[index] = nullptr;
    }
  } else {
    // Broker mode: close remote digitizer on broker
    if (client && client->IsConnected()) {
      client->CloseDigitizer(index);
    }
    if (digi[index]) { delete digi[index]; digi[index] = nullptr; }
    infoCache[index] = DigiInfoCache();
  }
}

void DigiManager::CloseAll() {
  if (mode == Mode::Standalone) {
    for (int i = 0; i < nDigi; i++) {
      CloseDigitizer(i);
    }
  } else {
    // Broker mode: clean up local dummies only, leave remote digitizers running
    for (int i = 0; i < nDigi; i++) {
      if (digi[i]) { delete digi[i]; digi[i] = nullptr; }
      infoCache[i] = DigiInfoCache();
    }
    Disconnect();
  }
  nDigi = 0;
}

//============================================ Info queries
int DigiManager::GetNChannels(int d) const {
  if (d < 0 || d >= nDigi) return 0;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetNChannels() : 0;
  return infoCache[d].nChannels;
}

unsigned int DigiManager::GetSerialNumber(int d) const {
  if (d < 0 || d >= nDigi) return 0;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetSerialNumber() : 0;
  return infoCache[d].serialNumber;
}

std::string DigiManager::GetModelName(int d) const {
  if (d < 0 || d >= nDigi) return "";
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetModelName() : "";
  return infoCache[d].modelName;
}

std::string DigiManager::GetFPGAType(int d) const {
  if (d < 0 || d >= nDigi) return "";
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetFPGAType() : "";
  return infoCache[d].fpgaType;
}

unsigned int DigiManager::GetFPGAVersion(int d) const {
  if (d < 0 || d >= nDigi) return 0;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetFPGAVersion() : 0;
  return infoCache[d].fpgaVersion; // the local dummy has none, this comes from the broker
}

unsigned short DigiManager::GetTick2ns(int d) const {
  if (d < 0 || d >= nDigi) return 0;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetTick2ns() : 0;
  return infoCache[d].tick2ns;
}

bool DigiManager::IsDummy(int d) const {
  if (d < 0 || d >= nDigi) return true;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->IsDummy() : true;
  return infoCache[d].isDummy;
}

bool DigiManager::IsDigiConnected(int d) const {
  if (d < 0 || d >= nDigi) return false;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->IsConnected() : false;
  return infoCache[d].isConnected;
}

//============================================ Parameter access

// ReadValue: reads from hardware and updates the local cache
std::string DigiManager::ReadValue(int d, const Reg& reg, int ch) {
  if (d < 0 || d >= nDigi) return "";
  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return "";
    std::lock_guard<std::mutex> lock(digiMutex[d]);
    return digi[d]->ReadValue(reg, ch); // reads from hardware + stores in cache
  } else {
    if (!client || !client->IsConnected()) return "";
    int nCh = GetNChannels(d);
    std::string val = client->ReadValue(d, reg.GetFullPara(ch, nCh));
    // Store in dummy's cache so GetSettingValueFromMemory works.
    /// WriteValueImpl, not WriteValue: this is a READ. Going through the logging overload would
    /// turn every panel refresh into a "change" line, and in broker mode the change log would
    /// report the board to itself as having been reprogrammed. P36.
    if (digi[d] && !val.empty()) {
      digi[d]->WriteValueImpl(reg, val, ch); // dummy object: stores in memory, no hardware
    }
    return val;
  }
}

// ReadValueFromCache: reads from local memory cache only (no hardware/network call)
std::string DigiManager::ReadValueFromCache(int d, const Reg& reg, int ch) {
  if (d < 0 || d >= nDigi || !digi[d]) return "";
  return digi[d]->GetSettingValueFromMemory(reg, ch);
}

// WriteValue: writes to hardware and updates the local cache with readback
bool DigiManager::WriteValue(int d, const Reg& reg, const std::string& value, int ch) {
  if (d < 0 || d >= nDigi) return false;
  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return false;
    std::lock_guard<std::mutex> lock(digiMutex[d]);
    return digi[d]->WriteValue(reg, value, ch); // writes hardware + stores in cache
  } else {
    if (!client || !client->IsConnected()) return false;
    int nCh = GetNChannels(d);
    /// ------------------------------------------------------------- P36, the change log
    /// In broker mode this process never touches the board, so there is no board write to hook:
    /// the whole answer arrives right here as (requested, readback, RPC status). Reporting from
    /// THIS point is what makes the log truthful; hooking Digitizer2Gen::WriteValue -- where
    /// master hooks it, and where this branch's dummy object is also called -- would report the
    /// cache write instead: the read-back as the "new value", ok=true from a store that cannot
    /// fail, and every path write from the CLI missing entirely. update_from_master.md §3h.
    ///
    /// Order matters: ReportSettingChange reads the OLD value out of settings memory, so it must
    /// run before the read-back is cached. Reverse them and every entry says "200 -> 200".
    bool ok = client->WriteValue(d, reg.GetFullPara(ch, nCh), value);
    /// The reason, captured NOW. client->ReadValue() below runs ExtractValue(), which overwrites
    /// lastError on its own failure -- read it after and a refused write would be reported with
    /// whatever the read-back complained about, or with nothing at all.
    const std::string writeError = ok ? std::string() : client->GetLastError();
    // Read back and cache — the hardware may adjust the value
    // For all-channel writes (ch=-1), read back from ch 0 (CAEN doesn't support wildcard reads)
    std::string readback;
    if (digi[d]) {
      int readCh = (ch == -1 && reg.GetType() == TYPE::CH) ? 0 : ch;
      readback = client->ReadValue(d, reg.GetFullPara(readCh, nCh));
    }
    if (digi[d]) {
      digi[d]->ReportSettingChange(reg, ch, value, readback, ok, writeError);
      if (!readback.empty()) {
        /// WriteValueImpl: the change was already reported above from the RPC answer. Through
        /// WriteValue this would log a second entry for the same write, with the read-back as
        /// its "requested" value.
        digi[d]->WriteValueImpl(reg, readback, ch); // store for all channels if ch=-1
      }
    }
    return ok;
  }
}

void DigiManager::SendCommand(int d, const Reg& reg) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return;
    std::lock_guard<std::mutex> lock(digiMutex[d]);
    digi[d]->SendCommand(reg.GetFullPara());
  } else {
    if (!client || !client->IsConnected()) return;
    int nCh = GetNChannels(d);
    client->SendCommand(d, reg.GetFullPara(-1, nCh));
  }
}

void DigiManager::SendCommand(int d, const std::string& cmd) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return;
    std::lock_guard<std::mutex> lock(digiMutex[d]);
    digi[d]->SendCommand(cmd);
  } else {
    if (!client || !client->IsConnected()) return;
    client->SendCommand(d, cmd);
  }
}

//============================================ ACQ control
void DigiManager::StartACQ(int d, int dataFormat, bool saveData, const std::string& fileNameBase) {
  if (d < 0 || d >= nDigi) return;

  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return;
    /// Same guard as BrokerServer::HandleStartACQ: assigning a second std::thread over a
    /// joinable one calls std::terminate() and takes the process down. Guard on acqON
    /// (atomic) rather than on the run file, so a no-save run is covered too.
    if (digi[d]->IsAcqOn()) {
      if (onLogMessage) onLogMessage("Digi-" + std::to_string(digi[d]->GetSerialNumber()) +
                                     " is already acquiring; START ignored.");
      return;
    }
    digi[d]->SetDataFormat(dataFormat);
    if (saveData && !fileNameBase.empty()) {
      digi[d]->OpenOutFile(fileNameBase);
    }
    isSaveData[d] = saveData;
    digi[d]->StartACQ();

    // Launch read thread. Arm both flags before starting: done must not be readable as true
    // from a previous run while this one is already looping.
    readThreadStop[d] = false;
    readThreadDone[d] = false;
    readThread[d] = std::thread(&DigiManager::ReadDataLoop, this, d);

  } else {
    if (!client || !client->IsConnected()) return;
    client->StartACQ(d, dataFormat, saveData, fileNameBase);
    // Immediately update cached ACQ state (don't wait for next scalar broadcast)
    std::lock_guard<std::mutex> lock(client->scalarMutex);
    client->scalarData[d].acqOn = true;
  }
}

bool DigiManager::StopACQ(int d, std::string * drainMissedSN) {
  if (d < 0 || d >= nDigi) return true;   // nothing was running to drain

  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return true;

    /// Ask the loop to exit FIRST. ReadDataLoop() holds digiMutex[d] while blocked in
    /// CAEN_FELib_ReadData(), so setting the flag after StopACQ() made the exit depend on an
    /// iteration that may never come. The flag is atomic and needs no lock.
    readThreadStop[d] = true;

    /// CAEN_FELib_StopACQ is a control command; the read loop is documented as safe to run
    /// alongside it (broker/BrokerServer.cpp does the same, "CAEN commands are thread-safe").
    digi[d]->StopACQ();

    // Wait for read thread, bounded -- see WaitForReadThreadDone in macro.h for why this is a
    /// warning cap and not a hard cap, and why detach() is not an option here.
    bool drained = true;
    if (readThread[d].joinable()) {
      if( !WaitForReadThreadDone(readThreadDone[d], DrainTimeoutMs) ){
        /// Wording differs from master's "force stop" deliberately: master's next act is Stop() plus
        /// an unbounded wait(). Here the stop flag was already set above, so there is nothing left
        /// to force -- we warn and then keep waiting for the drain.
        if (onLogMessage) {
          onLogMessage("Digi-" + std::to_string(digi[d]->GetSerialNumber())
                       + " <font style=\"color: red;\"><b>not responsive or not drained after "
                         + std::to_string(DrainTimeoutMs / 1000) + " sec; still waiting for the read thread.</b></font>");
        }
        drained = false;
        if (drainMissedSN) *drainMissedSN = std::to_string(digi[d]->GetSerialNumber());
      }
      readThread[d].join();
    }

    digi[d]->CloseOutFile();
    return drained;

  } else {
    if (!client || !client->IsConnected()) return true;
    /// The daemon waited for the drain on our behalf and says who did not make its cap.
    const std::string late = client->StopACQ(d);
    if (!late.empty()){
      if (drainMissedSN) *drainMissedSN = late;
      return false;
    }
    // Immediately update cached ACQ state (don't wait for next scalar broadcast)
    std::lock_guard<std::mutex> lock(client->scalarMutex);
    client->scalarData[d].acqOn = false;
    return true;
  }
}

bool DigiManager::IsACQOn(int d) const {
  if (d < 0 || d >= nDigi) return false;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->IsAcqOn() : false;
  // In broker mode, use cached scalar data (updated by subscription)
  if (client) {
    std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(client->scalarMutex));
    return client->scalarData[d].acqOn;
  }
  return false;
}

//============================================ File I/O
void DigiManager::SetSaveData(int d, bool onOff) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    isSaveData[d] = onOff;
  } else {
    if (client && client->IsConnected()) client->SetSaveData(d, onOff);
  }
}

void DigiManager::OpenFile(int d, const std::string& fileName) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    if (digi[d]) digi[d]->OpenOutFile(fileName);
  } else {
    if (client && client->IsConnected()) client->OpenFile(d, fileName);
  }
}

void DigiManager::CloseFile(int d) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    if (digi[d]) digi[d]->CloseOutFile();
  } else {
    if (client && client->IsConnected()) client->CloseFile(d);
  }
}

uint64_t DigiManager::GetTotalFileSize(int d) const {
  if (d < 0 || d >= nDigi) return 0;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetTotalFilesSize() : 0;
  if (client && client->IsConnected()) {
    auto fs = const_cast<BrokerClient*>(client)->GetFileStatus(d);
    return fs.totalFileSize;
  }
  return 0;
}

int DigiManager::GetOutFileIndex(int d) const {
  if (d < 0 || d >= nDigi) return 0;
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetOutFileIndex() : 0;
  if (client && client->IsConnected()) {
    return const_cast<BrokerClient*>(client)->GetFileStatus(d).fileIndex;
  }
  return 0;
}

std::string DigiManager::GetOutFileName(int d) const {
  if (d < 0 || d >= nDigi) return "";
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetOutFileName() : "";
  if (client && client->IsConnected()) {
    return const_cast<BrokerClient*>(client)->GetFileStatus(d).fileName;
  }
  return "";
}

//============================================ Settings
void DigiManager::SaveSettings(int d, const std::string& fileName) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    if (digi[d]) digi[d]->SaveSettingsToFile(fileName.empty() ? NULL : fileName.c_str());
  } else {
    if (client && client->IsConnected()) client->SaveSettingsFile(d, fileName);
  }
}

void DigiManager::ReadAllSettings(int d) {
  if (d < 0 || d >= nDigi) {
    printf("DigiManager::%s | digi %d out of range (nDigi=%d)\n", __func__, d, nDigi);
    return;
  }

  printf("DigiManager::%s | digi %d | %s\n", __func__, d,
         mode == Mode::Standalone ? "STANDALONE (hardware -> own cache)" : "BROKER (hardware -> server cache -> dump -> local cache)");

  if (mode == Mode::Standalone) {
    if (digi[d]) digi[d]->ReadAllSettings();
    else printf("DigiManager::%s | digi %d | no Digitizer2Gen, skipped\n", __func__, d);
  } else {
    if (!client || !client->IsConnected()) {
      printf("DigiManager::%s | digi %d | NOT connected to broker, cache untouched\n", __func__, d);
      return;
    }
    // The server reads the hardware into ITS cache and sends the whole thing back;
    // applying it here is what makes "Refresh Settings" actually refresh in broker mode.
    auto dump = client->ReadAllSettings(d);
    printf("DigiManager::%s | digi %d | dump: %zu path/value pairs\n", __func__, d, dump.size());
    if (dump.empty()) {
      // An empty dump means the server refused or the board is gone; the cache keeps its old
      // values either way, so the panel would silently show stale settings.
      printf("DigiManager::%s | digi %d | EMPTY dump (%s) -- cache left as-is\n",
             __func__, d, client->GetLastError().empty() ? "no error string" : client->GetLastError().c_str());
      return;
    }
    if (!digi[d]) {
      printf("DigiManager::%s | digi %d | no local dummy to apply into\n", __func__, d);
      return;
    }

    /// SetSettingValueFromPath returns false for a path it cannot parse. That was exactly the
    /// "CLI write never shows in the GUI" failure -- a one-level-off path split rejected every
    /// /ch/ /lvds/ /vga/ /group/ entry and the loop discarded the result, so the sync looked
    /// like it worked (dump received, loop ran) while nothing landed. Count it and say so.
    int applied = 0, rejected = 0;
    std::string firstReject;
    for (const auto& kv : dump) {
      if (digi[d]->SetSettingValueFromPath(kv.first, kv.second)) applied++;
      else { rejected++; if (firstReject.empty()) firstReject = kv.first; }
    }
    printf("DigiManager::%s | digi %d | applied %d, rejected %d%s%s\n",
           __func__, d, applied, rejected,
           rejected ? " | first rejected: " : "",
           rejected ? firstReject.c_str() : "");
  }
}

void DigiManager::ApplyParamToCache(int d, const std::string& path, const std::string& value) {
  if (d < 0 || d >= nDigi || !digi[d]) return;
  digi[d]->SetSettingValueFromPath(path, value);
}

bool DigiManager::LoadSettings(int d, const std::string& fileName, std::string* why) {
  auto refuse = [&](const std::string& m){ if (why) *why = m; return false; };
  if (d < 0 || d >= nDigi) return refuse("digitizer index out of range");

  if (mode == Mode::Standalone) {
    if (!digi[d]) return refuse("no digitizer object");
    /// The dummy is the case the panel used to silently "succeed" on. Its LoadSettingsFromFile()
    /// parses the file, fills the in-memory tables and returns true -- and a dummy never writes a
    /// setting to hardware (the write branch of that function is behind isConnected, which SetDummy
    /// does not set). Reporting that as a load would be the original lie, just moved up a layer.
    if (digi[d]->IsDummy())
      return refuse("this process holds a dummy, not the board -- the file was parsed into local memory only");
    int refused = 0;
    if (!digi[d]->LoadSettingsFromFile(fileName.empty() ? NULL : fileName.c_str(), &refused)){
      /// Two different failures, and the operator cannot act on them the same way: an unreadable file
      /// versus a board that said no to some of it. Before the count was plumbed through, both came
      /// out as "file unreadable?", which sends you to check a file that was fine.
      if (refused > 0) return refuse(std::to_string(refused) + " setting(s) were refused by the board (see console)");
      return refuse("LoadSettingsFromFile failed (file unreadable?)");
    }
    return true;
  }

  if (!client || !client->IsConnected()) return refuse("not connected to the broker");
  /// The broker holds the only CAEN handle, so the WRITE happens there. It answers OK or ERROR and
  /// CheckOK already captured the reason -- LoadSettingsFile used to discard it, which is the other
  /// half of the bug: the broker DID report failure and nothing downstream looked.
  if (client->LoadSettingsFile(d, fileName)) return true;
  return refuse("broker refused: " + (client->GetLastError().empty() ? std::string("no error string")
                                                                     : client->GetLastError()));
}

std::vector<Digitizer2Gen::SettingDiff> DigiManager::DiffWithSettings(
    int d, const std::vector<Digitizer2Gen::SettingLine> & lines) const {
  if (d < 0 || d >= nDigi || !digi[d]) return {};
  /// The same object in both modes, deliberately: standalone's is the board's own memory, broker's is
  /// the dummy fed by ReadAllSettings()'s dump. Both are settings MEMORY, which is what the diff
  /// compares against -- and both stop being "the board" the moment anyone writes without a
  /// read-back, hence the precondition in the header.
  return digi[d]->DiffWithSettings(lines);
}

int DigiManager::ApplySettingDiffs(int d, const std::vector<Digitizer2Gen::SettingDiff> & diffs,
                                   const std::string & logTitle, int * nWritten) {
  if (d < 0 || d >= nDigi) return (int) diffs.size();
  Digitizer2Gen * dg = digi[d];

  /// One change-log entry for the whole restore, so the log says "the settings came from setting_
  /// 46789_PHA.dat" rather than fifty separate widget-shaped lines. Nestable and cheap; in broker
  /// mode the per-write report comes from DigiManager::WriteValue, which honours an open group.
  Digitizer2Gen::ChangeGroup group(dg, logTitle);

  int nW = 0, nFail = 0;
  for (const auto & df : diffs) {
    const Reg * reg = dg ? dg->RegForId(df.id) : nullptr;
    if (!reg){
      /// The diff was produced FROM this board's tables, so a null here means the tables changed
      /// between the diff and the restore -- e.g. a firmware-type refresh landed in between. Writing
      /// the path string anyway would aim at whatever that path means now, so refuse the line and
      /// count it: the operator sees "N of M refused", and the console names it.
      nFail++;
      printf("ApplySettingDiffs | digi %d | id %d (%s) has no place in this board any more, skipped\n",
             d, df.id, df.para.c_str());
      continue;
    }
    nW++;
    if (!WriteValue(d, *reg, df.fileValue, df.index)) {
      nFail++;
      printf("ApplySettingDiffs | digi %d | REFUSED %s = %s\n", d, df.para.c_str(), df.fileValue.c_str());
    }
  }
  if (nWritten) *nWritten = nW;
  return nFail;
}

void DigiManager::SetSettingFileName(int d, const std::string& fileName) {
  if (d < 0 || d >= nDigi) return;
  if (mode == Mode::Standalone) {
    if (digi[d]) digi[d]->SetSettingFileName(fileName);
  } else {
    infoCache[d].settingFileName = fileName;
  }
}

std::string DigiManager::GetSettingFileName(int d) const {
  if (d < 0 || d >= nDigi) return "";
  if (mode == Mode::Standalone) return digi[d] ? digi[d]->GetSettingFileName() : "";
  return infoCache[d].settingFileName;
}

//============================================ Data access
/// d is bounds checked like every other accessor here. The scope reaches these through
/// cbScopeDigi->currentIndex(), which is -1 while the combo box is still empty.
RingBuffer<HitSummary, RingBufferSize>& DigiManager::GetRingBuffer(int d, int ch) {
  static RingBuffer<HitSummary, RingBufferSize> emptyHitBuf;
  if (d < 0 || d >= nDigi || ch < 0 || ch >= MaxNumberOfChannel) return emptyHitBuf;
  if (mode == Mode::Standalone) {
    if (!digi[d]) return emptyHitBuf;
    return digi[d]->ringBuffer[ch];
  } else {
    return client->GetRingBuffer(d, ch);
  }
}

RingBuffer<TraceSnapshot, TraceRingBufferSize>& DigiManager::GetTraceRingBuffer(int d) {
  static RingBuffer<TraceSnapshot, TraceRingBufferSize> emptyTraceBuf;
  if (d < 0 || d >= nDigi) return emptyTraceBuf;
  if (mode == Mode::Standalone) {
    if (!digi[d]) return emptyTraceBuf;
    return digi[d]->traceRingBuffer;
  } else {
    return client->GetTraceRingBuffer(d);
  }
}

//============================================ Scalar data
/// Digitizer2Gen::ReadValue() reports failure in-band: it returns "not connected" when the board is
/// down, or ErrorMsg() text when CAEN refuses the read. Those are not numbers. std::stoull would
/// throw, and this runs in a QTimer slot on the GUI thread, where an escaping exception is
/// std::terminate() -- one board dropping off the network would take the whole DAQ down. Parse
/// without throwing and treat anything unparseable as zero, which is what a stalled counter means.
static uint64_t ParseCounter(const std::string & s) {
  if( s.empty() ) return 0;
  errno = 0;
  char * end = nullptr;
  unsigned long long v = strtoull(s.c_str(), &end, 10);
  if( end == s.c_str() || errno == ERANGE ) return 0;  // no digits consumed, or overflow
  return v;
}

DigiManager::ScalarSnapshot DigiManager::GetScalarSnapshot(int d) {
  ScalarSnapshot snap = {};
  if (d < 0 || d >= nDigi) return snap;

  if (mode == Mode::Standalone) {
    if (!digi[d] || digi[d]->IsDummy()) return snap;
    // Poll values from digitizer under mutex
    std::lock_guard<std::mutex> lock(digiMutex[d]);
    int nCh = digi[d]->GetNChannels();
    for (int ch = 0; ch < nCh; ch++) {
      std::string timeStr  = digi[d]->ReadValue(PHA::CH::ChannelRealtime, ch);
      std::string rateStr  = digi[d]->ReadValue(PHA::CH::SelfTrgRate, ch);
      std::string countStr = digi[d]->ReadValue(PHA::CH::ChannelSavedCount, ch);
      snap.realTime[ch]   = ParseCounter(timeStr);
      snap.trgRate[ch]    = (uint32_t)ParseCounter(rateStr);
      snap.savedCount[ch] = ParseCounter(countStr);
    }
    snap.totalFileSize = digi[d]->GetTotalFilesSize();
    snap.acqOn = digi[d]->IsAcqOn();

    /// Board status: the LED / ACQ bit-fields and the ADC temperatures. The broker-mode path
    /// below gets these from PUB_SCALAR, filled by BrokerServer::PublishScalar(). Standalone has
    /// no such message, so read the same three node groups the same way -- otherwise
    /// DigiSettingsPanel::UpdatePanelFromMemory() paints all 19 LEDs and all 7 ACQ bits off and
    /// every temperature 0, which is what "board status not showing in standalone" was.
    /// ParseOrZero-equivalent: ReadValue() reports failure in-band ("not connected", ErrorMsg
    /// text), so anything unparseable must be 0 rather than a throw on the GUI thread.
    snap.ledStatus = (uint32_t)ParseCounter(digi[d]->ReadValue(PHA::DIG::LED_status));
    snap.acqStatus = (uint32_t)ParseCounter(digi[d]->ReadValue(PHA::DIG::ACQ_status));
    for (int i = 0; i < 8; i++) {
      std::string tempStr = (i < (int)PHA::DIG::TempSensADC.size())
                          ? digi[d]->ReadValue(PHA::DIG::TempSensADC[i]) : "";
      snap.tempADC[i] = (uint32_t)ParseCounter(tempStr);
    }

  } else {
    if (!client) return snap;
    std::lock_guard<std::mutex> lock(client->scalarMutex);
    auto& sd = client->scalarData[d];
    memcpy(snap.trgRate,    sd.trgRate,    sizeof(snap.trgRate));
    memcpy(snap.savedCount, sd.savedCount, sizeof(snap.savedCount));
    memcpy(snap.acceptRate, sd.acceptRate, sizeof(snap.acceptRate));
    memcpy(snap.realTime,   sd.realTime,   sizeof(snap.realTime));
    snap.totalFileSize = sd.totalFileSize;
    snap.acqOn = sd.acqOn;
    snap.ledStatus = sd.ledStatus;
    snap.acqStatus = sd.acqStatus;
    memcpy(snap.tempADC, sd.tempADC, sizeof(snap.tempADC));
  }
  return snap;
}

//============================================ Direct access (migration helper)
Digitizer2Gen* DigiManager::GetDigitizer(int d) {
  if (d < 0 || d >= nDigi) return nullptr;
  return digi[d];
}

//============================================ Internal
void DigiManager::ReadDataLoop(int digiIndex) {
  /// Validate the index BEFORE arming the guard: arming with an out-of-range index would set some
  /// OTHER digitizer's flag and let this caller hang forever.
  if (digiIndex < 0 || digiIndex >= MaxNumberOfDigitizer) return;

  /// Set on EVERY exit below -- the early return, a break, or an exception unwinding run() -- so a
  /// caller waiting on WaitForReadThreadDone() can never hang because we left the wrong way.
  struct DoneGuard {
    std::atomic<bool> & f;
    ~DoneGuard(){ f.store(true, std::memory_order_release); }
  } doneGuard{readThreadDone[digiIndex]};

  /// The reader is the thread that must not fall behind the board; see SetReadThreadPriority in
  /// macro.h for why this is a std::thread doing by hand what master asks QThread for.
  SetReadThreadPriority();

  if (!digi[digiIndex]) return;

  if (onLogMessage) {
    onLogMessage("Digi-" + std::to_string(digi[digiIndex]->GetSerialNumber())
                 + " ReadDataLoop started.");
  }

  while (!readThreadStop[digiIndex]) {
    if (!digi[digiIndex]) break;
    int ret;
    {
      std::lock_guard<std::mutex> lock(digiMutex[digiIndex]);
      ret = digi[digiIndex]->ReadData();

      /// STANDALONE-SAVE (§8): the guard was `ret > 0`, which is NEVER true. ReadData() returns a
      /// CAEN status and CAEN_FELib_Success is 0 -- the enum's maximum is 0 (codes 1..14 are
      /// CAEN_FELib_NodeType_t, delivered as an out-parameter by GetNodeProperties, never returned).
      /// So SaveDataToFile() was unreachable and a standalone saving run wrote nothing.
      /// Gate on Success, matching master:CustomThreads.h:43 and our own daemon loop
      /// (broker/BrokerServer.cpp:759) -- the two loops already proven on this bench.
      /// NOT unconditional: ReadData() returns at the `ret != Success` check below WITHOUT clearing
      /// `hit`, which is a persistent member, so a save on a timeout re-writes the PREVIOUS event.
      /// tests/check_standalone_save measures that duplication directly.
      if (ret == CAEN_FELib_Success && isSaveData[digiIndex]) {
        digi[digiIndex]->SaveDataToFile();
      }
    }

    /// A saving run whose file is gone must say so (master:9cbd0ae audit #3, re-homed: master's
    /// warning lived in ReadDataThread, which this branch never instantiates).
    /// BEFORE the break below, and outside the save branch: a dropped-hit condition frequently
    /// arrives together with a negative ret (the loop is about to exit), and anything placed after
    /// that break is unreachable -- which is the same dead-warning mistake as master's
    /// ReadDataThread site. Also outside digiMutex; see the note in macro.h.
    if (isSaveData[digiIndex] && digi[digiIndex]->GetFileWriteError()
        && FileWarnDue(lastFileWarn[digiIndex])) {
      if (onLogMessage) {
        onLogMessage(FileWarnText(digi[digiIndex]->GetSerialNumber(),
                                  digi[digiIndex]->GetOutFileName(),
                                  digi[digiIndex]->GetDroppedHitCount()));
      }
    }

    /// Raw: the blob holding the board's Stop Run event is the last thing the endpoint sends for a
    /// run, and it never returns CAEN_FELib_Stop after it. Waiting for that would run the loop until
    /// StopACQ's drain cap and record the run as truncated (master:d1236b7, re-homed: master's check
    /// lived in ReadDataThread, which this branch never instantiates). BEFORE the ret break: a run
    /// that ends on the event usually returns 0 or a timeout on the NEXT call, and anything placed
    /// after a break for ret < 0 would be unreachable on exactly those runs.
    if (digi[digiIndex]->StopRunSeen()) {
      if (onLogMessage) {
        onLogMessage("Digi-" + std::to_string(digi[digiIndex]->GetSerialNumber())
                     + " Stop Run event received.");
      }
      break;
    }

    /// STANDALONE-SAVE (§8), second half: `ret < 0` also caught CAEN_FELib_Timeout (-11), which is
    /// what CAEN_FELib_ReadData returns whenever no event arrives within its 100 ms. The thread
    /// therefore died almost immediately at any realistic rate -- and died silently, since the only
    /// trace was the "ReadDataLoop stopped" line at the foot of the loop.
    ///
    /// Timeout is the ONLY negative that must not end the loop: Stop (-12) is the endpoint's own
    /// "no more data", and -404 (unsupported firmware) and GenericError are conditions that cannot
    /// heal by looping. Master breaks only on Stop, which leaves it spinning at full CPU on -404;
    /// excluding just Timeout keeps master's idle-board behaviour without inheriting that spin.
    /// The 100 ms block inside ReadData() is the idle wait -- no sleep needed here.
    if (ret != CAEN_FELib_Success && ret != CAEN_FELib_Timeout) break;

    if (ret == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  if (onLogMessage && digi[digiIndex]) {
    onLogMessage("Digi-" + std::to_string(digi[digiIndex]->GetSerialNumber())
                 + " ReadDataLoop stopped.");
  }
}

void DigiManager::RefreshDigiInfo(int index) {
  if (mode != Mode::Broker || !client || !client->IsConnected()) return;
  auto info = client->GetDigiInfo(index);
  infoCache[index].serialNumber = info.serialNumber;
  infoCache[index].modelName    = info.modelName;
  infoCache[index].fpgaType     = info.fpgaType;
  infoCache[index].nChannels    = info.nChannels;
  infoCache[index].tick2ns      = info.tick2ns;
  infoCache[index].fpgaVersion  = info.fpgaVersion;
  infoCache[index].cupVersion   = info.cupVersion;   // the daemon has been sending it all along
  infoCache[index].isConnected  = info.isConnected;
}
