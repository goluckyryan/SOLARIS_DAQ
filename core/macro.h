#ifndef MACRO_H
#define MACRO_H

#define DebugMode 0 //process check, when 1, print out all function call

#define MaxNumberOfDigitizer 20
#define DAQLockFile "DAQLock.dat"
#define PIDFile  "pid.dat"

/// Index of the broker-mode flag in the POSITIONAL programSettings.txt.
/// DAQ:docs/experiment-workflow.md sec.1 is the field table; this constant is the machine-
/// readable half of it.
///
/// HOW THIS VALUE IS USED, because it is not how it looks. It is WRITE-ONLY at runtime:
/// parsing it needs the file to reach `count > 15`, but LoadProgramSettings then runs a live ZMQ
/// ping inside `if( count >= 3 )`, which sets `useBrokerMode = false` unconditionally and true
/// only on PONG. Any file long enough to carry field 15 is long enough to trigger the ping, so
/// the parsed value is ALWAYS overwritten -- by the ping result, which was itself written from
/// the last such result when the dialog was saved. The field records the broker's state at the
/// moment someone last pressed Save. Nothing reads it as a decision.
///
/// Therefore: to know whether a run will be standalone, PROBE (BrokerClient::Probe), do not read
/// this index. GUI/main.cpp used to read it -- hard-coded as `i == 11`, correct when written
/// (7dc7c81), then master appended four elog fields at 11-14 (cdf18ee, b20b9dc) and merging master
/// (8ab8d39, 2026-09-21) renumbered the switch to 15-18 while main.cpp, a DIFFERENT file with no
/// textual conflict, kept reading 11: it was testing the ELOG PORT for "1". "443" != "1", so the
/// lock was always taken and a leftover DAQLock.dat refused to open the GUI -- while the settings
/// panel still reported broker mode correctly, because that reads the switch. No compile error,
/// no conflict marker, no bad load, and the symptom named a different subsystem.
///
/// The constant is kept because the field is still WRITTEN and the table must stay positionally
/// honest, and because a merge that renumbers the switch must still be able to find every reader.
/// If you add a field, APPEND it (never insert mid-block, so older files keep loading) and change
/// this one number.
#define ProgramSettingsBrokerModeIndex 15
/// The two neighbours, for the one other reader of this file (GUI/main.cpp). It needs the
/// ENDPOINT to probe, not the cached flag -- see why above.
#define ProgramSettingsBrokerIPIndex     16
#define ProgramSettingsBrokerCmdPortIndex 17
#define SingleHistogramFillingTime 50  // ms between histogram fill refresh
#define MinFreeSpaceGB 10.0            // a saving run does not start with less free space on the raw-data disk

/// How long a stop is allowed to wait for one board's read thread to finish draining, per board.
/// Used by BOTH loops that wait (core/DigiManager.cpp standalone, broker/BrokerServer.cpp daemon)
/// and by the client socket that waits for the daemon's answer (broker/BrokerClient.cpp), which
/// must be longer than the cap or it gives up on a reply that is still legitimately coming.
/// Past it the stop reports the board as not drained: see MainWindow::StopACQ's drainWarning.
#define DrainTimeoutMs 10000

#include <string>
#include <atomic>
#include <chrono>
#include <thread>
#if defined(__linux__)
  #include <sys/resource.h>   // setpriority / PRIO_PROCESS  -> SetReadThreadPriority
  #include <sys/syscall.h>    // SYS_gettid
  #include <unistd.h>         // ::syscall
#endif

//^=================================
/// QCheckBox::checkStateChanged(Qt::CheckState) only exists from Qt 6.7; before that the box
/// emits stateChanged(int). This bench builds Qt 6.4.2, so connect through this alias to build
/// on both. The two signals differ in argument type, so a slot reached this way must take no
/// argument and read the box's state itself -- see the call sites in GUI/SOLARISpanel.cpp,
/// GUI/digiSettingsPanel.cpp and GUI/SingleHistograms.cpp.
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
/// callers report through different channels (onLogMessage vs PublishLog) -- and a false must not
/// stop at the log: a board still draining when the cap runs out leaves files that cannot be
/// verified as complete, so the caller also has to carry it into the run record. That is master's
/// point in 9cbd0ae (its "INCOMPLETE DATA" note), and the half this branch had not finished.
///
/// Lives in macro.h because both callers include it and neither can see the other's class.
///
/// The deadline is the named constant below, not a number at the call site: the client that waits
/// for the daemon's answer has to cover this same cap, and two literals would drift apart the
/// moment one of them is tuned.
inline bool WaitForReadThreadDone(const std::atomic<bool> & done, int timeoutMs = DrainTimeoutMs){
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while( !done.load(std::memory_order_acquire) ){
    if( std::chrono::steady_clock::now() >= deadline ) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

//^=================================
/// Raise the CALLING thread's priority, for the two data-read loops.
///
/// master starts its readers with `readDataThread[i]->start(QThread::HighestPriority)`
/// (mainwindow.cpp, scope.cpp). This branch never instantiates that QThread: its readers are
/// `std::thread` members, one in DigiManager's standalone path and one per board in the broker
/// daemon, and std::thread has no priority API at all. So the same thing is asked for here, from
/// inside the loop rather than from the starter, which is where the thread's own id exists.
///
/// -10 is what Qt maps HighestPriority to under the default SCHED_OTHER scheduler, and on Linux
/// setpriority(PRIO_PROCESS, tid, ...) is per-thread (the tid, not the pid — passing 0 or the pid
/// would raise the whole process, GUI thread included).
///
/// Deliberately silent, and deliberately non-realtime: without CAP_SYS_NICE the kernel refuses a
/// negative nice value, exactly as Qt's start(HighestPriority) fails to raise it and says nothing.
/// SCHED_FIFO/RR would need a privilege the DAQ host is not expected to have, and a reader that
/// cannot be preempted would take the machine down with it. A reader that stays at nice 0 because
/// the OS said no is a slower-but-alive run; that is the right failure mode.
inline void SetReadThreadPriority(){
#if defined(__linux__)
  const int tid = static_cast<int>(::syscall(SYS_gettid));
  if( tid > 0 ) setpriority(PRIO_PROCESS, static_cast<id_t>(tid), -10);
#endif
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

/// Accepted rate = delta of a monotonically growing hit count over delta of HOST time.
///
/// SHARED because this branch has TWO processes computing it. master (235be4e) has one process and
/// one call site, so its formula cannot disagree with itself; here the broker computes it for
/// broker mode and the GUI computes it for standalone, and the entire point of P16a is that the two
/// must not drift apart. A rate that is right in one mode and wrong in the other is worse than a
/// shared bug -- it looks like the mode, not the maths, is at fault.
///
/// WHY HOST TIME, not the board's ChannelRealtime: the count advances when ReadData() DELIVERS a
/// hit, so it accumulates over the host's interval, not over the stats snapshot's. Pairing a
/// host-delivered count with the board's clock is what made the old number wrong twice over.
/// AGENT.md §28b.
///
/// Returns 0 -- never a stale value -- when there is no baseline (first tick after start/open) or
/// the interval is under a second, where tick jitter dominates the division.
inline double AcceptRateFromDelta(unsigned long long nowCount, unsigned long long prevCount,
                                  long long nowNs, long long prevNs){
  if( prevNs <= 0 ) return 0;                     // no baseline yet
  const long long dtNs = nowNs - prevNs;
  if( dtNs <= 1000000000LL ) return 0;            // <= 1 s: jitter dominates
  if( nowCount < prevCount ) return 0;            // count went backwards: re-open or reset
  return (nowCount - prevCount) * 1e9 / (double)dtNs;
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