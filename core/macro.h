#ifndef MACRO_H
#define MACRO_H

#define DebugMode 0 //process check, when 1, print out all function call

#define MaxNumberOfDigitizer 20
#define DAQLockFile "DAQLock.dat"
#define PIDFile  "pid.dat"
#define SingleHistogramFillingTime 50  // ms between histogram fill refresh
#define MinFreeSpaceGB 10.0            // a saving run does not start with less free space on the raw-data disk

#include <string>
#include <atomic>
#include <chrono>
#include <thread>

//^=================================
/// QCheckBox::checkStateChanged(Qt::CheckState) only exists from Qt 6.7; before that the box
/// emits stateChanged(int). This bench builds Qt 6.4.2, so connect through this alias to build
/// on both. The two signals differ in argument type, so a slot reached this way must take no
/// argument and read the box's state itself -- see the call sites in GUI/SOLARISpanel.cpp,
/// GUI/digiSettingsPanel.cpp and GUI/SingleSpectra.cpp.
/// Ported from master:b6d2103 2026-11-06; see DAQ:agent/update_from_master.md 2a.
///
/// Guarded because this header is ALSO compiled without Qt: broker/Makefile:13 builds
/// ClassDigitizer2Gen.o and the broker/CLI objects with plain g++ and no Qt include path
/// ("Core objects (shared, compile without Qt)"), and macro.h is a listed dependency of that
/// rule. An unguarded #include <QtGlobal> there is a fatal error, verified 2026-11-06.
/// The macro itself needs only QT_VERSION/QT_VERSION_CHECK; QCheckBox must be declared at the
/// use site, which every Qt TU already does.
#if __has_include(<QtGlobal>)
#include <QtGlobal>
  #if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
    #define QCheckBoxStateSignal &QCheckBox::checkStateChanged
  #else
    #define QCheckBoxStateSignal &QCheckBox::stateChanged
  #endif
#endif

//^=================================
/// Wait up to timeoutMs for a read thread to report itself finished, WITHOUT abandoning it.
///
/// Why this exists: master:9cbd0ae audit #2 caps the drain with QThread::wait(10000). This branch
/// owns its read threads as std::thread (DigiManager standalone mode and the broker daemon), and
/// std::thread has no timed join -- the only alternatives are join() forever or detach(). Detaching
/// is NOT safe here: ReadDataLoop() touches `this`, digi[] and the open run file, and the caller
/// goes on to CloseOutFile()/CloseDigitizer()/delete the digitizer, so a detached thread is a
/// use-after-free waiting to happen. So the cap is a WARN cap, not a hard cap: past the deadline we
/// tell the operator and then keep waiting. That is exactly what master's fix really does too --
/// its second wait() after the timeout is unbounded.
///
/// Returns true if the thread finished within the deadline. The caller logs, because the two
/// callers report through different channels (onLogMessage vs PublishLog).
///
/// Lives in macro.h because both callers include it and neither can see the other's class.
inline bool WaitForReadThreadDone(const std::atomic<bool> & done, int timeoutMs = 10000){
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while( !done.load(std::memory_order_acquire) ){
    if( std::chrono::steady_clock::now() >= deadline ) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

//^=================================
/// A saving run whose output file is gone must NOT look like a healthy run.
///
/// The feature is master's, from CustomThreads.h ReadDataThread (audit #3, master:9cbd0ae): once
/// OpenOutFile()/SaveDataToFile() hits an open or write error the file is closed, every later hit
/// is dropped by SaveDataToFile()'s null-file guard, the board keeps acquiring, and the GUI still
/// shows "ACQ On" -- so the ONLY sign anything is wrong is this warning, throttled to one per
/// periodSec, carrying the running dropped count.
///
/// This branch cannot reuse master's warning site: ReadDataThread is never instantiated here
/// (DigiManager owns the read threads in standalone mode, BrokerServer::ReadDataLoop in daemon
/// mode), so master's emit is dead code on both paths. These two helpers let each live loop raise
/// the same alert through its own channel -- DigiManager::onLogMessage for the GUI, and
/// BrokerServer::PublishLog -> PUB_LOG_MESSAGE for every subscribed client. The wording and the
/// throttle live here so the two paths cannot drift apart.
///
/// Call these OUTSIDE digiMutex: PublishLog() takes pubSendMutex, and the read loop holds digiMutex
/// while blocked in CAEN_FELib_ReadData(). Nothing acquires them in the opposite order today
/// (PublishScalar is digi -> pubSend), but doing the check after the lock drops the coupling.
inline bool FileWarnDue(std::chrono::steady_clock::time_point & last, int periodSec = 10){
  const auto now = std::chrono::steady_clock::now();
  if( now - last < std::chrono::seconds(periodSec) ) return false;
  last = now;
  return true;
}

inline std::string FileWarnText(int serialNumber, const std::string & fileName,
                                unsigned long long dropped){
  return "Digi-" + std::to_string(serialNumber) +
         " <font style=\"color: red;\">WARNING: file open/write failed on " + fileName +
         " -- " + std::to_string(dropped) +
         " hits dropped and not saved (disk full?).</font>";
}

//^=================================
namespace Utility{
  /// either haha is "0xFFF" or "12435", convert to 10-base
  static unsigned long TenBase(std::string haha){
    if( haha.empty() ) return 0;
    if( haha.find("0x") != std::string::npos || haha.find("0X") != std::string::npos ){
      return std::stoul(haha, nullptr, 16);
    }
    return std::stoul(haha);
  }
}

//just to get rip of the warning;
const unsigned long ksjaldja = Utility::TenBase("0");

// if DebugMode is 1, define DebugPrint() to be printf(), else, DebugPrint() define nothing
#if DebugMode
#define DebugPrint(fmt, ...) printf(fmt "::%s\n",##__VA_ARGS__, __func__);
#else
#define DebugPrint(fmt, ...)
#endif


#endif