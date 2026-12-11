#include "mainwindow.h"

#include <QApplication>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QFile>
#include <QFileInfo>
#include <QDir>

#include "BrokerClient.h"

namespace {

/// Will this run be STANDALONE? That is the only question the DAQ lock needs answered, because
/// the lock exists to stop two standalone GUIs opening the same board (a duplicate
/// CAEN_FELib_Open wedges the first handle -- see broker/BrokerServer.h:48). Under a broker,
/// any number of GUIs may connect.
///
/// So ask the broker, do not read the file. programSettings.txt field 15 is a CACHE of the last
/// successful probe, written when the settings dialog is saved. MainWindow::LoadProgramSettings
/// overwrites it unconditionally with a live ping (the ping runs at count>=3, parsing the field
/// needs count>15, so every file that HAS the field also gets it overwritten): the parsed value
/// never reaches runtime at all. Reading the cached field here was wrong in both directions: broker up but
/// field 0 -> take a lock we do not need, and a leftover lock file then refuses to open the GUI
/// (the 2026-12-10 symptom); broker down but field 1 -> skip the lock, MainWindow's probe then
/// falls back to standalone anyway, and two standalone instances open the same board.
///
/// Costs one 1 s timeout, and MainWindow repeats the same probe a moment later.
///
/// The endpoint is read from the same positional file (fields 16/17) so a non-default broker
/// address is honoured here too.
bool WillRunStandalone(QString& warn){
  QString brokerIP = "localhost";
  int     cmdPort  = 5555;

  QFile settingsFile("programSettings.txt");
  if( settingsFile.open(QIODevice::Text | QIODevice::ReadOnly) ){
    QTextStream in(&settingsFile);
    for( int i = 0; !in.atEnd(); i++ ){
      QString line = in.readLine().trimmed();
      if      ( i == ProgramSettingsBrokerIPIndex      && !line.isEmpty() ) brokerIP = line;
      else if ( i == ProgramSettingsBrokerCmdPortIndex && !line.isEmpty() ) cmdPort  = line.toInt();
      if( i > ProgramSettingsBrokerCmdPortIndex ) break;
    }
    settingsFile.close();
  } else {
    warn = "programSettings.txt could not be read (" + settingsFile.errorString() +
           "), so probing the default " + brokerIP + ":" + QString::number(cmdPort) + ".";
  }

  const std::string ep = "tcp://" + brokerIP.toStdString() + ":" + std::to_string(cmdPort);
  return !BrokerClient::Probe(ep);
}

/// Is the PID recorded in the lock file THIS program, still running?
///
/// The lock used to be trusted blindly: a GUI that crashed or was kill -9'd left DAQLock.dat
/// behind forever, and the next start was refused with "already opened" pointing at a PID that
/// no longer existed. That is a stale lock, not a running DAQ, and it must not need a human.
///
/// Checking comm (not just that the PID exists) matters: PIDs are recycled, and killing an
/// unrelated process because it inherited our old PID is worse than the nuisance it fixes.
bool DaqLockIsLive(int pid, const QString& appName){
  if( pid <= 0 ) return false;

  const QString procDir = QStringLiteral("/proc/%1").arg(pid);
  if( !QDir(procDir).exists() ) return false;          // PID is gone

  QFile comm(procDir + "/comm");
  if( !comm.open(QIODevice::ReadOnly | QIODevice::Text) ) return true;  // exists, can't read -> assume live
  QTextStream in(&comm);
  const QString name = in.readLine().trimmed();
  comm.close();
  if( name.isEmpty() ) return true;

  // /proc/<pid>/comm is truncated to 15 characters (TASK_COMM_LEN). Compare against the
  // truncated name or a long TARGET would never match and we would clear the lock out from
  // under a running GUI, letting two standalone instances open the same board.
  return appName.left(15) == name;
}

} // namespace

int main(int argc, char *argv[]){

    printf("######### Starting SOLARIS DAQ....\n");

    QApplication a(argc, argv);

    QString settingsWarn;
    const bool standalone = WillRunStandalone(settingsWarn);
    if( !settingsWarn.isEmpty() ) qDebug().noquote() << "WARNING: " + settingsWarn;
    qDebug().noquote() << (standalone ? "No broker answering -- standalone mode, DAQ lock applies."
                                      : "Broker answering -- broker mode, no DAQ lock.");

    // In broker mode, skip DAQ lock — multiple GUIs can connect
    bool isLock = false;
    int pid = 0;

    if (standalone) {
      QFile lockFile(DAQLockFile);
      if( lockFile.open(QIODevice::Text | QIODevice::ReadOnly) ){
          QTextStream in(&lockFile);
          QString line = in.readLine();
          isLock = line.toInt();
          lockFile.close();
      }
      QFile pidFile(PIDFile);
      if( pidFile.open(QIODevice::Text | QIODevice::ReadOnly)){
          QTextStream in(&pidFile);
          QString line = in.readLine();
          pid = line.toInt();
          pidFile.close();
      }
    }

    if( isLock ) {

      const QString appName = QFileInfo(QCoreApplication::applicationFilePath()).fileName();

      if( !DaqLockIsLive(pid, appName) ){

        // Nobody owns the lock: the previous run died without cleaning up.
        qDebug().noquote()
            << "Stale " + QString(DAQLockFile) + " (PID " + QString::number(pid) +
               " is not this program any more) -- clearing it.";
        remove(DAQLockFile);
        remove(PIDFile);
        isLock = false;

      } else {

        qDebug() << "The DAQ program is already opened. PID is " + QString::number(pid) + ", and delete the " + DAQLockFile ;

        QMessageBox msgBox;
        msgBox.setWindowTitle("Oopss....");
        msgBox.setText("The DAQ program is already opened. \nPID is " + QString::number(pid) +
                       "\n You can kill the process by \"kill -9 " + QString::number(pid) +
                       "\" and delete the " + QString(DAQLockFile) +
                       "\n or click the \"Kill\" button");
        msgBox.setIcon(QMessageBox::Information);

        QPushButton * kill = msgBox.addButton("Kill and Open New", QMessageBox::AcceptRole);

        msgBox.setStandardButtons(QMessageBox::Ok);
        msgBox.setDefaultButton(QMessageBox::Ok);

        msgBox.exec();

        if(msgBox.clickedButton() == kill){
            remove(DAQLockFile);
            remove(PIDFile);
            QProcess::execute("kill", QStringList() << "-9" << QString::number(pid));
        }else{
            return 0;
        }
      }
    }

    if (standalone) {
      QFile lockFile2(DAQLockFile);
      lockFile2.open(QIODevice::Text | QIODevice::WriteOnly);
      lockFile2.write( "1" );
      lockFile2.close();

      QFile pidFile2(PIDFile);
      pidFile2.open(QIODevice::Text | QIODevice::WriteOnly);
      pidFile2.write(  QString::number(QCoreApplication::applicationPid() ).toStdString().c_str() );
      pidFile2.close();
    }

    printf("######### Open Main Window...\n");
    MainWindow w;
    w.show();
    return a.exec();

}
