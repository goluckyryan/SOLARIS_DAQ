#ifndef Scope_H
#define Scope_H


#include <QMainWindow>
#include <QChart>
#include <QChartView>
#include <QSpinBox>
#include <QLabel>
#include <QPushButton>
#include <QGroupBox>
#include <QCheckBox>
#include <QLineEdit>
#include <QElapsedTimer>
#include <QComboBox>
#include <QGridLayout>
#include <QLineSeries>
#include <QRubberBand>
#include <QMouseEvent>
#include <QGestureEvent>

#include "macro.h"
#include "ClassDigitizer2Gen.h"
#include "DigiManager.h"
#include "CustomThreads.h"
#include "CustomWidgets.h"

class Trace : public QChart{
public:
  explicit Trace(QGraphicsItem *parent = nullptr, Qt::WindowFlags wFlags = {})
    : QChart(QChart::ChartTypeCartesian, parent, wFlags){
    grabGesture(Qt::PanGesture);
    grabGesture(Qt::PinchGesture);
  }
  ~Trace(){}

protected:
  bool sceneEvent(QEvent *event){
    if (event->type() == QEvent::Gesture) return gestureEvent(static_cast<QGestureEvent *>(event));
    return QChart::event(event);
  }

private:
  bool gestureEvent(QGestureEvent *event){
    if (QGesture *gesture = event->gesture(Qt::PanGesture)) {
      QPanGesture *pan = static_cast<QPanGesture *>(gesture);
      QChart::scroll(-(pan->delta().x()), pan->delta().y());
    }

    if (QGesture *gesture = event->gesture(Qt::PinchGesture)) {
      QPinchGesture *pinch = static_cast<QPinchGesture *>(gesture);
      if (pinch->changeFlags() & QPinchGesture::ScaleFactorChanged) QChart::zoom(pinch->scaleFactor());
    }
    return true;
  }

private:

};

class TraceView : public QChartView{
public:
  TraceView(QChart * chart, QWidget * parent = nullptr): QChartView(chart, parent){
    m_isTouching = false;
    this->setRubberBand(QChartView::RectangleRubberBand);

    m_coordinateLabel = new QLabel(this);
    m_coordinateLabel->setStyleSheet("QLabel { color : black; }");
    m_coordinateLabel->setVisible(false);
    m_coordinateLabel->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    setMouseTracking(true);
  }

protected:
  bool viewportEvent(QEvent *event){
    if (event->type() == QEvent::TouchBegin) {
      m_isTouching = true;
      chart()->setAnimationOptions(QChart::NoAnimation);
    }
    return QChartView::viewportEvent(event);
  }
  void mousePressEvent(QMouseEvent *event){
    if (m_isTouching) return;
    QChartView::mousePressEvent(event);
  }
  void mouseMoveEvent(QMouseEvent *event){

    QPointF chartPoint = this->chart()->mapToValue(event->pos());
    QString coordinateText = QString("x: %1, y: %2").arg(QString::number(chartPoint.x(), 'f', 0)).arg(QString::number(chartPoint.y(), 'f', 0));
    m_coordinateLabel->setText(coordinateText);
    m_coordinateLabel->move(event->pos() + QPoint(10, -10));
    m_coordinateLabel->setVisible(true);
    if (m_isTouching) return;
    QChartView::mouseMoveEvent(event);

  }
  void mouseReleaseEvent(QMouseEvent *event){
    if (m_isTouching)  m_isTouching = false;
    chart()->setAnimationOptions(QChart::SeriesAnimations);
    QChartView::mouseReleaseEvent(event);
  }
  void leaveEvent(QEvent *event) override {
    m_coordinateLabel->setVisible(false);
    QChartView::leaveEvent(event);
  }
  void keyPressEvent(QKeyEvent *event){
    switch (event->key()) {
      case Qt::Key_Plus:  chart()->zoomIn(); break;
      case Qt::Key_Minus: chart()->zoomOut(); break;
      case Qt::Key_Left:  chart()->scroll(-10, 0); break;
      case Qt::Key_Right: chart()->scroll(10, 0); break;
      case Qt::Key_Up: chart()->scroll(0, 10); break;
      case Qt::Key_Down: chart()->scroll(0, -10);  break;
      case Qt::Key_R : chart()->axes(Qt::Vertical).first()->setRange(-16384, 65536); break;
      default: QGraphicsView::keyPressEvent(event); break;
    }
  }
  
private:
  bool m_isTouching;
  QLabel * m_coordinateLabel;
};

//^=======================================
class Scope : public QMainWindow{
  Q_OBJECT

public:
  Scope(DigiManager * digiManager, unsigned int nDigi, QMainWindow * parent = nullptr);
  ~Scope();

public slots:
  void ReadScopeSettings(); // read from digitizer and show;
  void UpdateSettingsFromMemeory();
  void StartScope();
  void StopScope();

private slots:
  void UpdateScope();
  void DrawTraceFromBuffer(int backIdx); // backIdx 0 = latest trace in the ring
  void ScopeControlOnOff(bool on);
  void ScopeReadSpinBoxValue(int iDigi, int ch, RSpinBox *sb, const Reg digPara);
  void ScopeReadComboBoxValue(int iDigi, int ch, RComboBox *cb, const Reg digPara);
  void ScopeMakeSpinBox(RSpinBox * &sb, QString str,  QGridLayout* layout, int row, int col, const Reg digPara);
  void ScopeMakeComoBox(RComboBox * &cb, QString str, QGridLayout* layout, int row, int col, const Reg digPara);
  void ProbeChange(RComboBox * cb[], const int size);

  void closeEvent(QCloseEvent * event){
    StopScope();  
    emit CloseWindow();
    event->accept();
  }

signals:

  void CloseWindow();
  void UpdateScalar();
  void SendLogMsg(const QString &msg);
  void UpdateOtherPanels();
  void TellSettingsPanelControlOnOff();
  void TellACQOnOff(const bool onOff);

private:

  DigiManager * digiManager;
  unsigned short nDigi;
  TimingThread * updateTraceThread;

  QGroupBox * settingBox;
  QGridLayout * bLayout; // for wave setting 

  std::vector<Reg> anaProbeList;
  std::vector<Reg> digiProbeList;

  QChart      * plot;
  QLineSeries * dataTrace[6];
  RComboBox   * cbScopeDigi;
  RComboBox   * cbScopeCh;
  QPushButton * bnScopeReset;
  QPushButton * bnScopeReadSettings;
  
  QCheckBox * chkSetAllChannel;
  QPushButton * bnScopeStart;
  QPushButton * bnScopeStop;
  
  QLineEdit * leTriggerRate;

  /// browse the trace ring buffer; only usable when the scope is stopped, see DrawTraceFromBuffer().
  /// plain QSpinBox, not RSpinBox: RSpinBox ignores wheelEvent and scrolling traces is the point.
  QSpinBox * sbTraceIdx;
  QLabel   * lbTraceIdx;

  RComboBox   * cbAnaProbe[2];
  RComboBox   * cbDigProbe[4];

  RSpinBox * sbRL; // record length
  RSpinBox * sbThreshold;
  RComboBox * cbPolarity;
  RComboBox * cbWaveRes;
  RSpinBox * sbPT; // pre trigger
  RSpinBox * sbDCOffset;
  
  //-------- PHA
  RSpinBox * sbTimeRiseTime;
  RSpinBox * sbTimeGuard;
  RComboBox * cbLowFreqFilter;

  RSpinBox * sbTrapRiseTime;
  RSpinBox * sbTrapFlatTop;
  RSpinBox * sbTrapPoleZero;

  RSpinBox * sbTrapPeaking;
  RSpinBox * sbBaselineGuard;
  RSpinBox * sbPileUpGuard;
 
  RComboBox * cbBaselineAvg;
  RComboBox * cbTrapPeakAvg;
  RSpinBox * sbEnergyFineGain;

  //--------- PSD

  RComboBox * cbbADCInputBaselineAvg;
  RSpinBox  * spbADCInputBaselineGuard;

  RSpinBox  * spbCFDDelay;
  RSpinBox  * spbCFDFraction;
  RComboBox * cbbSmoothingFactor;
  RSpinBox  * spbAbsBaseline;

  RComboBox * cbbTriggerFilter;
  RComboBox * cbbTimeFilterSmoothing;
  RSpinBox  * spbTimeFilterReTriggerGuard;
  RSpinBox  * spbPileupGap;

  RSpinBox  * spbGateLong;
  RSpinBox  * spbGateShort;
  RSpinBox  * spbGateOffset;
  RComboBox * cbbEnergyGain;

  bool allowChange;

  /// Is the scope's own temporary configuration live on the boards right now? Set by
  /// StartScope(), cleared by StopScope(). StopScope() is ALSO reached from closeEvent() and the
  /// destructor, and it restores the channel-enable / clock / WaveSaving backup taken at the last
  /// start -- so without this flag, simply closing the scope window (or quitting) wrote that stale
  /// backup back to the board, long after the user had changed those settings elsewhere.
  /// master:13455f8 fixed this on master; the same code is here. P36.
  bool scopeRunning = false;

  void ChangeDigitizer();

  void PlotSnapshot(const TraceSnapshot & ts, unsigned int traceLength, int sample2ns);

  /// The board's SelfTrgRate, read about once a second (see UpdateScope) rather than every 0.1 s
  /// tick. master:7225b42. Each read is a blocking round trip on the GUI THREAD -- 0.306 ms against
  /// the board standalone, 0.438 ms through the broker -- so at 10 ticks/s it is ~0.3-0.4 % of the
  /// UI thread. That is small, but the value cannot change faster than once a second ANYWAY:
  /// `selftrgrate` is defined by the board as "triggers in the previous second", so nine of those
  /// ten reads cannot possibly return anything new. Kept in sync with the accepted-rate window
  /// below so the two numbers on screen always describe the same interval.
  int           lastTrigRate = 0;
  int           trigDigi = -1, trigCh = -1;
  QElapsedTimer trigTimer;
  void RefreshTraceBrowser(); // re-range sbTraceIdx from the ring and redraw the latest

  void CleanUpSettingsGroupBox();
  void SetupPHA();
  void SetupPSD();

  // remembee setting, once the scope stop, restore it.

  void RestoreSettings(bool changeBoard); // except channelEnable
  bool originalValueSet;

  short oldCh, oldDigi;
  std::string channelEnable[MaxNumberOfDigitizer][MaxNumberOfChannel];
  std::string waveSaving;
  std::string waveTriggerSource; 

  std::string clockSource;
  std::string startSource;
  std::string syncOutMode;

};

#endif