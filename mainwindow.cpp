#include "mainwindow.h"
#include "ui_mainwindow.h"
#include "locke_log.h"

#include <QDir>
#include <QDebug>
#include <QTcpSocket>
#include <QElapsedTimer>
#include <QThread>


// mm → angleControl
inline int64_t mmToAngleControl(double mm)
{
    // 1 mm = 60° , 1° = 100 LSB
    return static_cast<int64_t>(mm * 60.0 * 100.0);  // mm * 6000
}

// 单点“无进展”判定：2 秒内距目标没有缩短 0.05mm 就视为卡滞。
constexpr qint64 kArriveStallMs = 2000;
// 被检测轴超过这么久没有新的有效位置回包，就暂停卡滞计时：
// 此时无法区分“电机没动”和“回包丢了/被网关改坏”，不能按卡滞处理。
constexpr qint64 kPosFeedbackFreshMs = 1500;
// 运动到位预计时间 = 距离/限速 × 安全系数 + 固定余量（覆盖加减速/通信延迟/速度偏差）。
// 在预计运动时间内，即使位置回包丢失也只保持轮询重试，不重发、不停机；
// 超过预计运动时间后进入两阶段超时重发：
//   第1阶段：1s 内每 200ms 重发一次，共 5 次；
//   停等 500ms；第2阶段：1s 内每 100ms 重发一次，共 10 次；
//   仍无回应/无进展才停机。总宽限约 2.6s，共 15 次重发。
constexpr double kMoveTimeSafetyFactor = 1.2;
constexpr qint64 kMoveTimeMarginMs = 2500;
// 预计运动时间最小下限：避免距离≈0 时预计时间=0ms 立刻进入超时重发
constexpr qint64 kMinExpectedMoveMs = 1000;
// 防撞/堵转快速保护（放宽阈值避免误判）：
//   启动宽限期内不判；正常运动距离应单调减小。
//   只有被检测轴最近 kCollisionRecentFeedbackMs 内有有效位置回包时才参与判定，
//   回包间歇期自动暂停并重置进展计时，避免网关波动/丢包被当成“没动”。
//   若距离比历史最小距离变大超过 kCollisionReboundMm(撞后回弹/反向)，
//   或反馈正常、距目标仍 >1mm 且 kCollisionNoProgressMs 无新进展(顶住不动)，才立即 0x81 停止。
//   机械压力导致变慢但只要仍在靠近目标(刷新历史最好距离)就不会触发。
constexpr qint64 kCollisionStartGraceMs = 1500;
constexpr qint64 kCollisionNoProgressMs = 1500;
constexpr qint64 kCollisionRecentFeedbackMs = 800;
constexpr float  kCollisionReboundMm = 2.0f;
constexpr int    kArriveTickMs = 100;               // 到位检测节拍(支持 200/100ms 重发节奏)
constexpr qint64 kPostTimeoutPhase1IntervalMs = 200;
constexpr int    kPostTimeoutPhase1Resends = 5;
constexpr qint64 kPostTimeoutPhaseGapMs = 500;
constexpr qint64 kPostTimeoutPhase2IntervalMs = 100;
constexpr int    kPostTimeoutPhase2Resends = 10;
constexpr int    kPostTimeoutMaxResends = kPostTimeoutPhase1Resends + kPostTimeoutPhase2Resends;

// 超时后已重发 resendsDone 次时，距离下一次检查/重发需要等待多久
static qint64 postTimeoutRetryWaitMs(int resendsDone)
{
    if (resendsDone < kPostTimeoutPhase1Resends)
        return kPostTimeoutPhase1IntervalMs;
    if (resendsDone == kPostTimeoutPhase1Resends)
        return kPostTimeoutPhaseGapMs;
    return kPostTimeoutPhase2IntervalMs;
}

// 日志用：距离上次有效位置回包多久
static QString posAgeText(const QElapsedTimer& t, bool valid)
{
    return valid ? QString::number(t.elapsed()) + QStringLiteral("ms")
                 : QString::fromUtf8("从未收到");
}



MainWindow::MainWindow(QWidget *parent) :
    QMainWindow(parent),
    ui(new Ui::MainWindow)
{
    ui->setupUi(this);

    initWidget();
    connectFun();
}

MainWindow::~MainWindow()
{
    qCInfo(lcUi) << "主窗口关闭, 扫查状态: 停止" << stopScan << "当前点" << currentPathIndex << "/" << path.size()
                 << "位置" << position.x << position.y;
    // scanCtrl 是 new 出来且没有父对象，不显式销毁就永远不会走析构：
    // 结果是退出时 0x80 断使能不发送，socket 也只能等进程结束由系统关闭。
    delete scanCtrl;
    scanCtrl = nullptr;
    delete ui;
}

void MainWindow::saveseting(){


    settings->setValue("IP_Edit", ui->IP_Edit->text());
    settings->setValue("port_Edit", ui->port_Edit->text());

    settings->setValue("sweepSpeed", ui->sweepSpeed->text());

    settings->setValue("xlenght", ui->x_lenght->text());
    settings->setValue("ylenght", ui->y_lenght->text());
    settings->setValue("step", ui->y_step->text());

    // 三个勾选状态持久化，下次打开保持上次设置
    settings->setValue("autoBackOrigin", ui->autoBackOriginCheck->isChecked());
    settings->setValue("loopScan",   ui->loopScanCheck->isChecked());
    settings->setValue("freeMotion", ui->freeMotionCheck->isChecked());
    settings->setValue("invertX",    ui->invertXCheck->isChecked());
    settings->setValue("invertY",    ui->invertYCheck->isChecked());

    // 速度类输入框也一并保存（之前有些只在 editingFinished 才存）
    settings->setValue("backOrigin_velocity", ui->backOrigin_velocity->text());
    settings->setValue("jog_velocity",        ui->jog_velocity->text());
    settings->setValue("stepSpeed",           ui->stepSpeed->text());


    // 扫查轴下拉
    settings->setValue("scanAxis",   ui->comboBox_2->currentIndex());





    settings->sync();  // 强制写入磁盘
    if (settings->status() != QSettings::NoError) {
        qCWarning(lcUi) << "参数保存失败:" << settings->fileName() << "status" << settings->status();
    } else {
        qCDebug(lcUi) << "参数已保存:" << settings->fileName();
    }
}

void MainWindow::initWidget()
{
    //    ScanControlAbstract *temp;
    scanCtrl = new ScanControlHuiChuan();


    // 配置目录：程序目录可写时沿用程序目录/date；装到 Program Files 时
    // 自动落到 %LOCALAPPDATA%/Locke/date，避免 QSettings 写入被拒绝。
    QString appDataPath = lockeLog::dataRoot() + "/date";
    QDir dir(appDataPath);
    if (!dir.exists())
        dir.mkpath(".");

    settings=new QSettings(appDataPath+"/settings.ini", QSettings::IniFormat);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && QT_CONFIG(textcodec)
    // Qt5 的 INI 默认按本地 8 位编码读写；区域名是中文，必须显式 UTF-8
    settings->setIniCodec("UTF-8");
#endif
    qCInfo(lcUi) << "配置文件" << settings->fileName() << "编码 UTF-8";

    ui->backOrigin_velocity->setText(settings->value("backOrigin_velocity", "0").toString());
    ui->jog_velocity->setText(settings->value("jog_velocity", "0").toString());


    ui->sweepSpeed->setText(settings->value("sweepSpeed", "").toString());
    ui->stepSpeed->setText(settings->value("stepSpeed", "").toString());

    ui->x_lenght->setText(settings->value("xlenght", "").toString());
    ui->y_lenght->setText(settings->value("ylenght", "").toString());
    ui->y_step->setText(settings->value("step", "").toString());

    ui->IP_Edit->setText(settings->value("IP_Edit", "192.168.1.13").toString());
    ui->port_Edit->setText(settings->value("port_Edit", "8802").toString());

    // 三个勾选状态：默认全不勾，从配置回读
    ui->loopScanCheck->setChecked(settings->value("loopScan", false).toBool());
    ui->autoBackOriginCheck->setChecked(settings->value("autoBackOrigin", false).toBool());
    ui->freeMotionCheck->setChecked(settings->value("freeMotion", false).toBool());
    ui->invertXCheck->setChecked(settings->value("invertX",  false).toBool());
    ui->invertYCheck->setChecked(settings->value("invertY",  false).toBool());

    // 扫查轴下拉
    ui->comboBox_2 ->setCurrentIndex(settings->value("scanAxis",   0).toInt());

    auto *scanSpeedValidator = new QDoubleValidator(0.0, 999999.0, 3, this);
    scanSpeedValidator->setNotation(QDoubleValidator::StandardNotation);
    ui->sweepSpeed->setValidator(scanSpeedValidator);

    auto *stepSpeedValidator = new QDoubleValidator(0.0, 999999.0, 3, this);
    stepSpeedValidator->setNotation(QDoubleValidator::StandardNotation);
    ui->stepSpeed->setValidator(stepSpeedValidator);

    scanCtrl->setModbusTcpIP(ui->IP_Edit->text());

    scanCtrl->setModbusPort(ui->port_Edit->text().toInt());

    scanCtrl->speed=ui->jog_velocity->text().toFloat()*6000;

    qCInfo(lcUi) << "加载配置" << settings->fileName()
                 << "网关" << ui->IP_Edit->text() << ui->port_Edit->text()
                 << "扫查轴" << ui->comboBox_2->currentText()
                 << "扫查轴长" << ui->x_lenght->text() << "步进轴长" << ui->y_lenght->text()
                 << "步进" << ui->y_step->text()
                 << "扫查速度" << ui->sweepSpeed->text() << "步进速度" << ui->stepSpeed->text()
                 << "点动速度" << ui->jog_velocity->text() << "回原速度" << ui->backOrigin_velocity->text()
                 << "X反向" << ui->invertXCheck->isChecked() << "Y反向" << ui->invertYCheck->isChecked();
}




void MainWindow::connectFun()
{


    connect(scanCtrl, &ScanControlAbstract::tcpStateChange,
            this, [this](bool connected) {
        qCInfo(lcUi) << "连接状态变化:" << (connected ? "已连接" : "未连接")
                     << "网关" << ui->IP_Edit->text() << ui->port_Edit->text()
                     << "扫查进度" << currentPathIndex << "/" << path.size();
        ui->connectBtn->setText(connected ? "discon" : "conect");
        if (!connected) {
            // 断线后旧位置已不可信，显示占位符并要求重新收到回包后才参与到位判定
            firstPosReceived = false;
            ui->xCurPos->setText("--");
            ui->yCurPos->setText("--");
        }
    });
    ui->xCurPos->setText("--");
    ui->yCurPos->setText("--");


    connect(scanCtrl, &ScanControlAbstract::positionChangex, this, &MainWindow::updatePosition);
    connect(scanCtrl, &ScanControlAbstract::positionChangey, this, &MainWindow::updatePosition2);

    // 先把界面上的 IP/端口写进控制器，再发起连接，否则修改 IP 后第一次点击仍连旧地址
    connect(ui->connectBtn, &QPushButton::clicked, this, &MainWindow::on_connectBtn_clicked);
    connect(ui->connectBtn, &QPushButton::clicked, scanCtrl, &ScanControlAbstract::on_connectBtn_clicked);

    connect(ui->startScanBtn, &QPushButton::clicked, this, &MainWindow::setStart);

    // “修复”：清除驱动器错误标志（协议 0x9B），只发指令，不影响扫查进度
    connect(ui->resetScanBtn, &QPushButton::clicked, scanCtrl, &ScanControlAbstract::on_alarmReset);

    connect(ui->backZeroScanBtn, &QPushButton::clicked, this, &MainWindow::on_backZero);
    connect(ui->endScanBtn, &QPushButton::clicked, this, &MainWindow::scanEnd);

    connect(ui->xAddBtn, &QPushButton::pressed, scanCtrl, &ScanControlAbstract::on_xAddBtn_pressed);
    connect(ui->xAddBtn, &QPushButton::released, scanCtrl, &ScanControlAbstract::on_xAddBtn_released);
    connect(ui->xSubBtn, &QPushButton::pressed, scanCtrl, &ScanControlAbstract::on_xSubBtn_pressed);
    connect(ui->xSubBtn, &QPushButton::released, scanCtrl, &ScanControlAbstract::on_xSubBtn_released);

    connect(ui->yAddBtn, &QPushButton::pressed, scanCtrl, &ScanControlAbstract::on_yAddBtn_pressed);
    connect(ui->yAddBtn, &QPushButton::released, scanCtrl, &ScanControlAbstract::on_yAddBtn_released);
    connect(ui->ySubBtn, &QPushButton::pressed, scanCtrl, &ScanControlAbstract::on_ySubBtn_pressed);
    connect(ui->ySubBtn, &QPushButton::released, scanCtrl, &ScanControlAbstract::on_ySubBtn_released);


    connect(ui->backOrigin_velocity, &QLineEdit::editingFinished, this, &MainWindow::backOrigin_velocity);
    connect(ui->jog_velocity, &QLineEdit::editingFinished, this, &MainWindow::jog_velocity);



    connect(ui->setMOrigin, &QPushButton::clicked, this, &MainWindow::setMOrigin);

    // 把 X/Y 反向勾选同步到控制器，让点动按键方向也跟着翻
    auto syncInvert = [this]() {
        qCInfo(lcUi) << "方向设置: X反向" << ui->invertXCheck->isChecked()
                     << "Y反向" << ui->invertYCheck->isChecked();
        scanCtrl->invertXAxis = ui->invertXCheck->isChecked();
        scanCtrl->invertYAxis = ui->invertYCheck->isChecked();
        saveseting();   // 勾选变化立即落盘，避免崩溃丢配置
    };
    connect(ui->invertXCheck, &QCheckBox::toggled, this, syncInvert);
    connect(ui->invertYCheck, &QCheckBox::toggled, this, syncInvert);
    // 循环执行勾选变化也写盘
    connect(ui->freeMotionCheck, &QCheckBox::toggled, this, [this](bool checked){
        qCInfo(lcUi) << "自由运动" << (checked ? "勾选" : "取消");
        if (!checked) {
            stopFreeMotion();
            scanCtrl->on_stop();
        }
        saveseting();
    });
    connect(ui->autoBackOriginCheck, &QCheckBox::toggled, this, [this](bool checked){
        qCInfo(lcUi) << "自动回原" << (checked ? "勾选" : "取消");
        saveseting();
    });
    connect(ui->loopScanCheck, &QCheckBox::toggled, this, [this](bool checked){
        qCInfo(lcUi) << "循环执行" << (checked ? "勾选" : "取消");
        saveseting();
    });
    syncInvert();   // 初始态同步一次（不会重复写盘，因为值没变）

    // 所有输入框 editingFinished 即落盘；下拉框 currentIndexChanged 即落盘
    auto saveOnEdit = [this]{ saveseting(); };
    QList<QLineEdit*> edits = {
        ui->IP_Edit, ui->port_Edit,
        ui->sweepSpeed,
        ui->x_lenght, ui->y_lenght, ui->y_step,
        ui->backOrigin_velocity, ui->jog_velocity,
        ui->stepSpeed,
    };
    for (auto *e : edits) {
        connect(e, &QLineEdit::editingFinished, this, saveOnEdit);
    }
    connect(ui->comboBox_2, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int){ saveseting(); });
}




// X 轴电机物理 +方向 与 UI/路径上的 +X 方向相反，所以基础先取负，
// 用户再通过 invertXCheck 进一步翻转一次（适配设备实际安装方向）。
// 收到位置 → 立刻参与到位判定（事件驱动，不再依赖 50ms 轮询比较）。
void MainWindow::updatePosition(float pos)
{
    float v = -pos;
    if (ui->invertXCheck->isChecked()) v = -v;
    position.x = v;
    hasPosRxX = true;
    lastPosRxX.restart();
    if (!firstPosReceived) qCInfo(lcPos) << "收到首个位置回包: X =" << v << "mm";
    firstPosReceived = true;
    ui->xCurPos->setText(QString::number(v, 'f', 2));
    if (freeMotionActive) checkFreeMotionX();
    else if (arriveActive) checkArrival();
}

void MainWindow::updatePosition2(float pos)
{
    float v = pos;
    if (ui->invertYCheck->isChecked()) v = -v;
    position.y = v;
    hasPosRxY = true;
    lastPosRxY.restart();
    if (!firstPosReceived) qCInfo(lcPos) << "收到首个位置回包: Y =" << v << "mm";
    firstPosReceived = true;
    ui->yCurPos->setText(QString::number(v, 'f', 2));
    if (freeMotionActive) checkFreeMotionY();
    else if (arriveActive) checkArrival();
}







void MainWindow::backOrigin_velocity(){

    qCInfo(lcUi) << "回原速度设为" << ui->backOrigin_velocity->text() << "mm/s";
    saveseting();
}

void MainWindow::jog_velocity(){

    scanCtrl->speed=ui->jog_velocity->text().toFloat()*6000;
    qCInfo(lcUi) << "点动速度设为" << ui->jog_velocity->text() << "mm/s";
    if (!(ui->jog_velocity->text().toDouble() > 0.0))
        qCWarning(lcUi) << "点动速度 <= 0，点动按钮将不会让电机运动";
    saveseting();
}

uint32_t MainWindow::axisCommandSpeed(bool isXAxisCommand) const
{
    const bool scanAxisIsX = (ui->comboBox_2->currentIndex() == 0);
    const double sweepDps = ui->sweepSpeed->text().toDouble();
    double stepDps = ui->stepSpeed->text().toDouble();
    if (!(stepDps > 0.0)) {
        stepDps = sweepDps;
    }

    const bool isScanAxisCommand = isXAxisCommand ? scanAxisIsX : !scanAxisIsX;
    const double dps = isScanAxisCommand ? sweepDps : stepDps;
    return uint32_t(dps * 6000.0);
}

Point2D MainWindow::pathPointToPhysicalTargets(const Point2D& point) const
{
    Point2D targets;
    const bool scanAxisIsX = (ui->comboBox_2->currentIndex() == 0);

    if (scanAxisIsX) {
        targets.x = -point.x;
        targets.y =  point.y;
    } else {
        targets.x = -point.y;
        targets.y =  point.x;
    }

    if (ui->invertXCheck->isChecked()) targets.x = -targets.x;
    if (ui->invertYCheck->isChecked()) targets.y = -targets.y;
    return targets;
}

void MainWindow::sendXAxisUiTarget(double targetUiX, uint32_t maxSpeed)
{
    double xPhysical = -targetUiX;
    if (ui->invertXCheck->isChecked()) xPhysical = -xPhysical;
    scanCtrl->motorId  = 0x02;
    scanCtrl->runPosintion(mmToAngleControl(xPhysical), maxSpeed);
}

void MainWindow::sendYAxisUiTarget(double targetUiY, uint32_t maxSpeed)
{
    double yPhysical = targetUiY;
    if (ui->invertYCheck->isChecked()) yPhysical = -yPhysical;
    scanCtrl->motorId  = 0x01;
    scanCtrl->runPosintion(mmToAngleControl(yPhysical), maxSpeed);
}

void MainWindow::stopFreeMotion()
{
    freeMotionActive = false;
    freeMotionAxisXEnabled = false;
    freeMotionAxisYEnabled = false;
    freeMotionRangeX = 0.0f;
    freeMotionRangeY = 0.0f;
    freeMotionTargetX = 0.0f;
    freeMotionTargetY = 0.0f;
    if (freeGuardTimer)
        freeGuardTimer->stop();
    freeBestDistX = -1.0f;
    freeBestDistY = -1.0f;
}

void MainWindow::startFreeMotion()
{
    stopFreeMotion();

    arriveActive = false;
    arriveManual = false;
    if (arriveTimer) {
        arriveTimer->stop();
        arriveTimer->deleteLater();
        arriveTimer = nullptr;
    }

    const bool scanAxisIsX = (ui->comboBox_2->currentIndex() == 0);
    const float scanRange = ui->x_lenght->text().toFloat();
    const float stepRange = ui->y_lenght->text().toFloat();

    freeMotionRangeX = scanAxisIsX ? scanRange : stepRange;
    freeMotionRangeY = scanAxisIsX ? stepRange : scanRange;

    freeMotionAxisXEnabled = !qFuzzyIsNull(freeMotionRangeX);
    freeMotionAxisYEnabled = !qFuzzyIsNull(freeMotionRangeY);
    freeMotionTargetX = freeMotionAxisXEnabled ? freeMotionRangeX : 0.0f;
    freeMotionTargetY = freeMotionAxisYEnabled ? freeMotionRangeY : 0.0f;
    freeMotionActive = freeMotionAxisXEnabled || freeMotionAxisYEnabled;

    if (!freeMotionActive) return;

    qCInfo(lcScan) << "自由运动目标: X" << (freeMotionAxisXEnabled ? QString::number(freeMotionTargetX) : QString("不动"))
                   << "Y" << (freeMotionAxisYEnabled ? QString::number(freeMotionTargetY) : QString("不动"))
                   << "速度X" << axisCommandSpeed(true) / 6000.0 << "Y" << axisCommandSpeed(false) / 6000.0 << "mm/s";
    if (freeMotionAxisXEnabled) {
        sendXAxisUiTarget(freeMotionTargetX, axisCommandSpeed(true));
    }
    if (freeMotionAxisYEnabled) {
        if (freeMotionAxisXEnabled) {
            // 50ms 后发 Y；期间若点“结束”/切换流程则取消，避免结束后电机仍被带动
            const quint64 flow = homeMotionSeq;
            QTimer::singleShot(50, this, [this, flow]() {
                if (!freeMotionActive || stopScan || homeMotionSeq != flow) {
                    qCInfo(lcScan) << "自由运动: 流程已结束/切换，取消尚未发出的 Y 轴指令";
                    return;
                }
                sendYAxisUiTarget(freeMotionTargetY, axisCommandSpeed(false));
            });
        } else {
            sendYAxisUiTarget(freeMotionTargetY, axisCommandSpeed(false));
        }
    }
    startFreeMotionGuard();
}

void MainWindow::resetFreeAxisGuard(bool isX)
{
    if (isX) {
        freeGraceX.restart();
        freeProgressX.restart();
        freeBestDistX = freeMotionAxisXEnabled
                ? std::fabs(freeMotionTargetX - position.x) : -1.0f;
    } else {
        freeGraceY.restart();
        freeProgressY.restart();
        freeBestDistY = freeMotionAxisYEnabled
                ? std::fabs(freeMotionTargetY - position.y) : -1.0f;
    }
}

void MainWindow::startFreeMotionGuard()
{
    if (!freeGuardTimer) {
        freeGuardTimer = new QTimer(this);
        freeGuardTimer->setInterval(kArriveTickMs);
        connect(freeGuardTimer, &QTimer::timeout, this, &MainWindow::checkFreeMotionGuard);
    }
    resetFreeAxisGuard(true);
    resetFreeAxisGuard(false);
    freeGuardTimer->start();
}

// 自由运动防撞/堵转保护：与扫查点位同一套判据。
// 每个轴换向后重新计宽限期；回包不新鲜时暂停判定；回弹>2mm 或反馈新鲜 1.5s 无进展立即停机。
void MainWindow::checkFreeMotionGuard()
{
    if (!freeMotionActive || stopScan) {
        if (freeGuardTimer)
            freeGuardTimer->stop();
        return;
    }

    bool trigger = false;
    QString axisName;
    QString reason;
    auto checkAxis = [&](bool isX) {
        if (trigger)
            return;
        const bool enabled = isX ? freeMotionAxisXEnabled : freeMotionAxisYEnabled;
        if (!enabled)
            return;
        const qint64 age = isX ? (hasPosRxX ? lastPosRxX.elapsed() : -1)
                               : (hasPosRxY ? lastPosRxY.elapsed() : -1);
        const bool recent = age >= 0 && age <= kCollisionRecentFeedbackMs;
        const float target = isX ? freeMotionTargetX : freeMotionTargetY;
        const float cur = isX ? position.x : position.y;
        const float dist = std::fabs(target - cur);
        float& best = isX ? freeBestDistX : freeBestDistY;
        QElapsedTimer& progress = isX ? freeProgressX : freeProgressY;
        const QElapsedTimer& grace = isX ? freeGraceX : freeGraceY;

        if (!recent) {
            // 回包间隙：重置进展计时，避免丢帧误判
            progress.restart();
            return;
        }
        if (best < 0)
            best = dist;
        if (dist < best - 0.05f) {
            best = dist;
            progress.restart();
        }
        if (grace.elapsed() <= kCollisionStartGraceMs || dist <= 1.0f)
            return;

        const bool rebound = (dist - best) > kCollisionReboundMm;
        const bool stalled = progress.elapsed() >= kCollisionNoProgressMs;
        if (rebound || stalled) {
            trigger = true;
            axisName = isX ? QStringLiteral("X") : QStringLiteral("Y");
            reason = rebound ? QString::fromUtf8("检测到回弹/反向移动")
                             : QString::fromUtf8("长时间无进展");
        }
    };
    checkAxis(true);
    checkAxis(false);

    if (!trigger)
        return;

    qCCritical(lcScan) << "自由运动疑似碰撞/堵转，立即停止:" << axisName << "轴" << reason
                       << "目标X" << freeMotionTargetX << "Y" << freeMotionTargetY
                       << "当前位置" << position.x << position.y
                       << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                       << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY);
    stopFreeMotion();
    stopScan = true;
    arriveActive = false;
    arriveManual = false;
    ++homeMotionSeq;
    if (arriveTimer) {
        arriveTimer->stop();
        arriveTimer->deleteLater();
        arriveTimer = nullptr;
    }
    scanCtrl->on_end();
    enableManualControls();
}

void MainWindow::checkFreeMotionX()
{
    if (!freeMotionActive || !freeMotionAxisXEnabled || stopScan) return;
    if (std::fabs(position.x - freeMotionTargetX) >= 0.5f) return;

    freeMotionTargetX = (std::fabs(freeMotionTargetX) < 0.01f) ? freeMotionRangeX : 0.0f;
    qCDebug(lcScan) << "自由运动 X 换向, 新目标" << freeMotionTargetX;
    scanCtrl->saveTrustedPositionNow();
    sendXAxisUiTarget(freeMotionTargetX, axisCommandSpeed(true));
    resetFreeAxisGuard(true);
}

void MainWindow::checkFreeMotionY()
{
    if (!freeMotionActive || !freeMotionAxisYEnabled || stopScan) return;
    if (std::fabs(position.y - freeMotionTargetY) >= 0.5f) return;

    freeMotionTargetY = (std::fabs(freeMotionTargetY) < 0.01f) ? freeMotionRangeY : 0.0f;
    qCDebug(lcScan) << "自由运动 Y 换向, 新目标" << freeMotionTargetY;
    scanCtrl->saveTrustedPositionNow();
    sendYAxisUiTarget(freeMotionTargetY, axisCommandSpeed(false));
    resetFreeAxisGuard(false);
}



// 弓形扫描路径生成
//   xLength：扫查轴长(可正可负，符号决定 X 方向)
//   yLength：步进轴长(可正可负，符号决定 Y 方向；==0 表示单轴往复)
//   yStep  ：步进长度(>=0；==0 或 yLength==0 时退化为单轴 X 往复)
// 返回路径点序列，相邻两点之间只有一个轴在动，方便分轴下发。
std::vector<Point2D> MainWindow::generateBowScanPathDense(
        float xLength,
        float yLength,
        float yStep
        )
{
    std::vector<Point2D> path;

    // 起点
    path.push_back({0.0f, 0.0f});

    // 退化情形：步进长度或步进轴长为 0 → 仅做 X 单轴往复一次
    //   生成 (0,0) → (xLength,0) → (0,0)
    //   这样勾选"循环执行"时就是不停往复扫描。
    if (qFuzzyIsNull(yLength) || qFuzzyIsNull(yStep)) {
        if (!qFuzzyIsNull(xLength)) {
            path.push_back({xLength, 0.0f});
        }
        qCInfo(lcScan) << "生成路径点数:" << path.size() << "(single-axis sweep)";
        return path;
    }

    // 正常弓形：根据 yLength 符号决定推进方向，yStep 取绝对值后加上正确符号
    const float ySign  = (yLength >= 0) ? 1.0f : -1.0f;
    const float stepAbs = std::fabs(yStep);
    const float dy     = ySign * stepAbs;     // 每次步进的 y 增量(带符号)
    const float yEnd   = yLength;             // 终止位置(同符号)

    bool leftToRight = true;
    float x = 0.0f;
    float y = 0.0f;

    // 比较函数：朝 yEnd 的方向是否还没走完
    auto notReachedEnd = [&](float yy) {
        return ySign > 0 ? (yy <= yEnd + 1e-4f) : (yy >= yEnd - 1e-4f);
    };

    while (notReachedEnd(y)) {
        // 1. X 走整段
        x = leftToRight ? xLength : 0.0f;
        path.push_back({x, y});

        // 2. Y 步进一次
        y += dy;
        if (!notReachedEnd(y)) break;

        path.push_back({x, y});

        // 3. 方向反转
        leftToRight = !leftToRight;
    }

    qCInfo(lcScan) << "生成路径点数:" << path.size()
             << "xLen:" << xLength << "yLen:" << yLength << "yStep:" << yStep;
    return path;
}




void MainWindow::on_connectBtn_clicked(){

    qCInfo(lcUi) << "点击 连接/断开, 界面地址" << ui->IP_Edit->text() << ui->port_Edit->text();
    // 点“连接”时重新套用 WiFi 策略：只让 TS_F1_8825 自动连接、其它热点手动，网卡最高性能。
    // 按钮显示 discon 表示当前已连接、这次是断开操作，不需要重做 WiFi 设置。
    if (ui->connectBtn->text() != QStringLiteral("discon")) {
        qCInfo(lcUi) << "点击连接: 重新应用 WiFi 热点策略(仅 TS_F1_8825 自动)与网卡最高性能";
        enforceWifiForGatewayConnect();
    }
    bool portOk = false;
    const int port = ui->port_Edit->text().toInt(&portOk);
    if (!portOk || port <= 0 || port > 65535)
        qCWarning(lcUi) << "端口无效:" << ui->port_Edit->text();
    scanCtrl->setModbusTcpIP(ui->IP_Edit->text());
    scanCtrl->setModbusPort(port);

}
// 下发回原(目标 0)位置指令，返回本次序号；尚未发出的延迟 Y 指令可用 homeMotionSeq 取消
quint64 MainWindow::issueHomeMotion()
{
    const double speedMmS = ui->backOrigin_velocity->text().toDouble();
    if (!(speedMmS > 0.0))
        qCWarning(lcScan) << "回原速度 <= 0，电机不会运动";
    const uint32_t maxSpeed = static_cast<uint32_t>(speedMmS * 6000.0);
    const quint64 seq = ++homeMotionSeq;
    const int64_t angleControl = mmToAngleControl(0);

    // 两轴回零命令进入控制器发送队列串行发出，期间位置轮询照常进行
    scanCtrl->motorId = 0x02;
    scanCtrl->runPosintion(angleControl, maxSpeed);

    QTimer::singleShot(50, this, [this, seq, maxSpeed]() {
        if (homeMotionSeq != seq) {
            qCInfo(lcScan) << "回原: 已取消尚未发出的 Y 轴回原指令";
            return;
        }
        scanCtrl->motorId = 0x01;
        scanCtrl->runPosintion(mmToAngleControl(0), maxSpeed);
    });
    return seq;
}

void MainWindow::on_backZero(){
    qCInfo(lcScan) << "回原: 当前位置" << position.x << position.y
                   << "回原速度" << ui->backOrigin_velocity->text() << "mm/s";
    if (!stopScan || arriveActive || freeMotionActive) {
        // 扫查/自由运动/上一次回原还在进行：先完整执行结束流程(停电机、清路径与定时器)再回原
        qCInfo(lcScan) << "回原: 当前有扫查/运动进行中(扫查中" << !stopScan
                       << "到位检测" << arriveActive << "自由运动" << freeMotionActive
                       << ")，先结束当前流程再回原";
        stopScan = true;
        stopFreeMotion();
        arriveActive = false;
        arriveManual = false;
        ++homeMotionSeq;
        if (arriveTimer) {
            arriveTimer->stop();
            arriveTimer->deleteLater();
            arriveTimer = nullptr;
        }
        currentPathIndex = 0;
        path.clear();
        scanCtrl->on_end();
    }

    if (!(ui->backOrigin_velocity->text().toDouble() > 0.0)) {
        qCWarning(lcScan) << "回原速度 <= 0，未执行回原";
        enableManualControls();
        return;
    }

    // 回原途中禁用人工操作，避免点动/设零/再次运动与回原到位检测冲突
    ui->xAddBtn->setEnabled(false);
    ui->xSubBtn->setEnabled(false);
    ui->yAddBtn->setEnabled(false);
    ui->ySubBtn->setEnabled(false);
    ui->backOrigin_velocity->setEnabled(false);
    ui->jog_velocity->setEnabled(false);
    ui->setMOrigin->setEnabled(false);

    const quint64 seq = issueHomeMotion();
    // 两轴指令都发出后，启动与扫查同一套到位/防撞/超时重发检测
    QTimer::singleShot(100, this, [this, seq]() {
        if (homeMotionSeq != seq) {
            qCInfo(lcScan) << "回原: 到位监控启动已取消(已有新流程接管)";
            return;
        }
        Point2D originPt{0.0f, 0.0f};
        startArriveCheck(originPt, true, true, true);
    });
}


void MainWindow::sendNextPoint()
{
    if(currentPathIndex >= path.size()){
        const qint64 usedMs = scanElapsed.isValid() ? scanElapsed.elapsed() : 0;
        qCInfo(lcScan) << "扫查完成: 共" << path.size() << "点, 用时" << usedMs / 1000.0 << "s"
                       << "卡滞重发" << scanResendTotal << "次";

        // 只有勾选“自动回原”时，才允许回原并按循环配置继续扫查。
        if(!stopScan
                && ui->autoBackOriginCheck->isChecked()
                && ui->loopScanCheck->isChecked()){
            qCInfo(lcScan) << "循环执行: 回原后开始下一轮";
            scanElapsed.start();
            scanResendTotal = 0;

            // 扫查中途的循环回原沿用扫查到位检测（已有防撞保护），不走手动回原模式
            issueHomeMotion();

            currentPathIndex = 0;
            Point2D originPt;
            originPt.x = 0;
            originPt.y = 0;
            startArriveCheck(originPt, true, true);  // 回原点，检测两轴
            return;
        }

        // 未勾选自动回原时，扫查完成后直接停止在当前位置。
        if (ui->autoBackOriginCheck->isChecked()) {
            on_backZero();
        } else {
            stopScan = true;
            stopFreeMotion();
            arriveActive = false;
            if (arriveTimer) {
                arriveTimer->stop();
                arriveTimer->deleteLater();
                arriveTimer = nullptr;
            }
            // 扫查结束、电机已停在最后一点：断使能，方便操作员手推调整
            qCInfo(lcScan) << "扫查结束: 请求断使能，松开 X/Y 电机";
            scanCtrl->releaseMotors();
            ui->xAddBtn->setEnabled(true);
            ui->xSubBtn->setEnabled(true);
            ui->yAddBtn->setEnabled(true);
            ui->ySubBtn->setEnabled(true);
            ui->backOrigin_velocity->setEnabled(true);
            ui->jog_velocity->setEnabled(true);
            ui->setMOrigin->setEnabled(true);
        }
        return;


    }

    Point2D p = path[currentPathIndex];
    // 关键优化：只下发实际有变化的轴的命令
    //   - 弓形路径相邻两点本来就只有一个轴在变，发"X 不动 + Y 不动"的废命令
    //     会和位置查询在网关里粘帧，导致真正要动的那条命令被吞 → 15s 卡死。
    //   - 现在比对前一点，哪个轴变了只发哪个；两个都变才间隔 50ms 防粘帧。
    Point2D prev{0.0f, 0.0f};
    if (currentPathIndex > 0) prev = path[currentPathIndex - 1];

    const Point2D currentTargets = pathPointToPhysicalTargets(p);
    const Point2D previousTargets = pathPointToPhysicalTargets(prev);

    bool xMotorChanged = std::fabs(currentTargets.x - previousTargets.x) > 0.01f;
    bool yMotorChanged = std::fabs(currentTargets.y - previousTargets.y) > 0.01f;
    // 第一点：电机不一定真的在原点，强制把两个物理轴都发一遍当作"go-home"
    if (currentPathIndex == 0) { xMotorChanged = true; yMotorChanged = true; }

    qCInfo(lcScan) << arrivePointLabel() << "/" << path.size()
                   << "目标(扫查,步进)" << p.x << p.y
                   << "电机坐标(X,Y)" << currentTargets.x << currentTargets.y
                   << "下发X" << xMotorChanged << "下发Y" << yMotorChanged;

    // 速度选择规则：
    //   - 扫查轴是 x：X 方向变化用扫查速度，Y 方向变化是步进 → 用步进速度
    //   - 扫查轴是 y：Y 方向变化用扫查速度，X 方向变化是步进 → 用步进速度
    //   - 第一点 go-home：X、Y 各自用对应"扫查方向"的扫查速度兜底
    //   - 步进速度若没填或非法，回退到扫查速度，避免 0 速命令把电机锁住
    const uint32_t xMaxSpeed = axisCommandSpeed(true);
    const uint32_t yMaxSpeed = axisCommandSpeed(false);

    auto sendX = [this, currentTargets, xMaxSpeed]() {
        scanCtrl->motorId  = 0x02;
        scanCtrl->runPosintion(mmToAngleControl(currentTargets.x), xMaxSpeed);
    };
    auto sendY = [this, currentTargets, yMaxSpeed]() {
        scanCtrl->motorId  = 0x01;
        scanCtrl->runPosintion(mmToAngleControl(currentTargets.y), yMaxSpeed);
    };

    if (xMotorChanged && yMotorChanged) {
        // 两轴都要动：X 立即发，Y 隔 50ms 防粘帧，再延迟启动到位检测。
        // 结束/回原/新流程会递增 homeMotionSeq 或 stopScan=true，未发出的延迟指令自动取消。
        const quint64 flow = homeMotionSeq;
        sendX();
        QTimer::singleShot(50, this, [this, flow, currentTargets, yMaxSpeed]() {
            if (stopScan || homeMotionSeq != flow) {
                qCInfo(lcScan) << "扫查: 流程已结束/切换，取消尚未发出的 Y 轴点位指令";
                return;
            }
            scanCtrl->motorId  = 0x01;
            scanCtrl->runPosintion(mmToAngleControl(currentTargets.y), yMaxSpeed);
        });
        // 在Y轴命令发送后再启动检测（100ms = 50ms发Y + 50ms余量）
        QTimer::singleShot(100, this, [this, p, flow]() {
            if (stopScan || homeMotionSeq != flow) {
                qCInfo(lcScan) << "扫查: 流程已结束/切换，取消延迟启动的到位监控";
                return;
            }
            startArriveCheck(p, true, true);  // 两轴都要检测
        });
    } else if (xMotorChanged) {
        // 只动 X：直接发，没有可粘帧的对象
        sendX();
        startArriveCheck(p, true, false);  // 只检测X轴
    } else if (yMotorChanged) {
        // 只动 Y：直接发，省掉以前那条没用的 X 废命令
        sendY();
        startArriveCheck(p, false, true);  // 只检测Y轴
    } else {
        // 都没变：电机已就位，直接进到位检测，会立刻命中
        startArriveCheck(p, false, false);  // 都不检测（立即命中）
    }
}




// 启动到位检测：记录目标点、开计时器，不再 50ms 轮询比较位置；
// 真正的判定在 updatePosition*() 收到回包后触发的 checkArrival() 里。
// arriveTimer 只作为"超时兜底"：
//   - 3s 内连一次位置回包都没收到 → TCP 异常，停扫查；
//   - 单点长时间没有进展 → 先重发，仍无进展则停机报警(阈值按距离/速度自适应)。
void MainWindow::startArriveCheck(Point2D target, bool checkX, bool checkY, bool manual)
{
    ++arriveToken;
    if(arriveTimer){
        arriveTimer->stop();
        arriveTimer->deleteLater();
        arriveTimer = nullptr;
    }
    if(stopScan && !manual){
        qCDebug(lcScan) << "到位检测未启动: 扫查已停止";
        arriveActive = false;
        arriveManual = false;
        return;
    }

    arriveTarget = target;
    arriveCheckX = checkX;  // 保存X轴检测标志
    arriveCheckY = checkY;  // 保存Y轴检测标志
    arriveActive = true;
    arriveManual = manual;
    arriveResendCount = 0;
    arriveLastDist = -1.0f;
    arriveElapsed.start();
    arriveStallSince.start();
    arriveStallAccumMs = 0;
    arriveStallPaused = false;
    arriveExpectedReached = false;
    arriveProgressSince.start();
    arriveBestDist = -1.0f;

    // 预估本次运动到位需要的时间：距离 / 限速 × 安全系数 + 固定余量。
    // 在此之前收不到有效位置回包只保持轮询重试，不停机也不消耗重发次数。
    double expectedMoveMs = 0.0;
    const bool scanAxisIsX = (ui->comboBox_2->currentIndex() == 0);
    const double xSpeedMmS = axisCommandSpeed(true) / 6000.0;   // 6000 个 0.01°/s = 1 mm/s
    const double ySpeedMmS = axisCommandSpeed(false) / 6000.0;
    auto addExpected = [&expectedMoveMs](float targetUi, float curUi, double speedMmS) {
        const double d = std::fabs(double(targetUi) - double(curUi));
        if (d > 0.0 && speedMmS > 0.01) {
            const double ms = d / speedMmS * 1000.0;
            if (ms > expectedMoveMs)
                expectedMoveMs = ms;
        }
    };
    double initialDistSq = 0.0;
    if (manual) {
        // 手动回原：两轴都以回原速度回 0，距离按界面坐标到原点计算
        const double backSpeedMmS = ui->backOrigin_velocity->text().toDouble();
        if (backSpeedMmS > 0.01) {
            addExpected(0.0, position.x, backSpeedMmS);
            addExpected(0.0, position.y, backSpeedMmS);
        }
        initialDistSq = double(position.x) * position.x + double(position.y) * position.y;
    } else if (scanAxisIsX) {
        if (checkX) { addExpected(target.x, position.x, xSpeedMmS); const float dx = target.x - position.x; initialDistSq += dx * dx; }
        if (checkY) { addExpected(target.y, position.y, ySpeedMmS); const float dy = target.y - position.y; initialDistSq += dy * dy; }
    } else {
        if (checkX) { addExpected(target.y, position.x, xSpeedMmS); const float dx = target.y - position.x; initialDistSq += dx * dx; }
        if (checkY) { addExpected(target.x, position.y, ySpeedMmS); const float dy = target.x - position.y; initialDistSq += dy * dy; }
    }
    const float initialDist = float(std::sqrt(initialDistSq));
    arriveBestDist = initialDist;
    arriveExpectedMs = expectedMoveMs > 0.0
            ? qint64(expectedMoveMs * kMoveTimeSafetyFactor) + kMoveTimeMarginMs
            : 0;
    if ((checkX || checkY) && arriveExpectedMs < kMinExpectedMoveMs)
        arriveExpectedMs = kMinExpectedMoveMs;
    // 初始位置已经在到达容差(0.5mm)内、且本次扫查已经收到过真实位置回包：
    // 不需要等下一次回包/重发，直接触发一次到位判定进入下一点
    if ((checkX || checkY) && firstPosReceived && initialDist <= 0.5f) {
        QTimer::singleShot(0, this, [this]() {
            if (arriveActive && (arriveManual || !stopScan))
                checkArrival();
        });
    }
    if (arriveExpectedMs > 0) {
        qCDebug(lcScan) << arrivePointLabel() << "预计运动时间" << arriveExpectedMs
                        << "ms (理论" << qint64(expectedMoveMs) << "ms, X限速" << xSpeedMmS
                        << "mm/s Y限速" << ySpeedMmS << "mm/s) 目标" << arriveTarget.x << arriveTarget.y
                        << "当前位置" << position.x << position.y;
    }

    arriveTimer = new QTimer(this);
    arriveTimer->setInterval(kArriveTickMs);   // 100ms 节拍：支持超时后 200ms/100ms 重发节奏
    connect(arriveTimer, &QTimer::timeout, this, [this]() {
        if (!arriveActive) {
            arriveTimer->stop();
            arriveTimer->deleteLater();
            arriveTimer = nullptr;
            return;
        }
        // 不再因为“3s 内没收到任何位置回包”就直接停扫：
        // 预计运动时间内拿不到有效位置只说明回包有问题，持续轮询重试即可；
        // 是否停机由下面的“预计运动时间 → 2s 重试窗口 → 重发 2 次后停机”节奏决定。
        // 当前距离：只检测需要运动的轴，避免非运动轴漂移影响判定
        float dist = 0.0f;
        if (ui->comboBox_2->currentIndex() == 0) {
            // 扫查轴是X，步进轴是Y
            if (arriveCheckX) {
                float dx = arriveTarget.x - position.x;
                dist += dx * dx;
            }
            if (arriveCheckY) {
                float dy = arriveTarget.y - position.y;
                dist += dy * dy;
            }
        } else {
            // 扫查轴是Y，步进轴是X
            if (arriveCheckX) {
                float dx = arriveTarget.y - position.x;
                dist += dx * dx;
            }
            if (arriveCheckY) {
                float dy = arriveTarget.x - position.y;
                dist += dy * dy;
            }
        }
        dist = std::sqrt(dist);

        const qint64 elapsedMs = arriveElapsed.elapsed();
        // 首次越过预计运动时间：从这里开始才启用“重试判定 → 重发 2 次 → 停机”逻辑，
        // 重置计时与重发预算，保证超过预计时间后仍按 2s 节奏重试再停。
        const bool rawTimeUp = (arriveExpectedMs <= 0) || (elapsedMs > arriveExpectedMs);
        if (!arriveExpectedReached && rawTimeUp && arriveExpectedMs > 0) {
            arriveExpectedReached = true;
            arriveStallSince.restart();
            arriveStallAccumMs = 0;
            arriveStallPaused = false;
            arriveResendCount = 0;
            qCWarning(lcScan) << arrivePointLabel()
                              << "已超过预计运动时间" << arriveExpectedMs << "ms，开始重试判定"
                              << "目标" << arriveTarget.x << arriveTarget.y
                              << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                              << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                              << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY)
                              << "检测轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
        }
        const bool motionTimeUp = rawTimeUp;

        // 反馈新鲜度：被检测轴必须有近期有效位置回包，才能区分
        // “电机没动”和“回包丢了/被网关改坏”。
        const qint64 xAgeMs = hasPosRxX ? lastPosRxX.elapsed() : -1;
        const qint64 yAgeMs = hasPosRxY ? lastPosRxY.elapsed() : -1;
        const bool xFresh = !arriveCheckX || (xAgeMs >= 0 && xAgeMs <= kPosFeedbackFreshMs);
        const bool yFresh = !arriveCheckY || (yAgeMs >= 0 && yAgeMs <= kPosFeedbackFreshMs);
        if (!xFresh || !yFresh) {
            // 回包不新鲜/停更期间无法判断电机是否真的没动：
            // 重置防撞进展计时与历史最短距离，恢复后重新给完整宽限期，
            // 不能把通讯中断的时间算进“长时间无进展”导致恢复瞬间误停。
            arriveProgressSince.restart();
            arriveBestDist = -1.0f;
            if (!motionTimeUp) {
                // 预计运动时间内拿不到位置回包：只暂停卡滞判定、保持轮询重试，不停机
                if (!arriveStallPaused) {
                    arriveStallAccumMs += arriveStallSince.elapsed();
                    arriveStallPaused = true;
                    qCDebug(lcScan) << arrivePointLabel()
                                    << "位置回包停更，运动预计时间内仅轮询重试"
                                    << "预计" << arriveExpectedMs << "ms 已过" << elapsedMs << "ms"
                                    << "目标" << arriveTarget.x << arriveTarget.y
                                    << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                                    << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                                    << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY);
                }
                return;
            }
            // 已超过预计运动时间仍拿不到有效回包：两阶段重发
            // 第1阶段 1s 内每 200ms 一次共 5 次 → 停等 500ms →
            // 第2阶段 1s 内每 100ms 一次共 10 次 → 仍无回包才停机
            if (!arriveStallPaused) {
                arriveStallPaused = true;
                arriveStallSince.restart();
                arriveStallAccumMs = 0;
            }
            const qint64 noFeedbackMs = arriveStallSince.elapsed();
            const qint64 waitMs = postTimeoutRetryWaitMs(arriveResendCount);
            if (noFeedbackMs < waitMs)
                return;
            if (arriveResendCount < kPostTimeoutMaxResends) {
                ++arriveResendCount;
                ++scanResendTotal;
                qCWarning(lcScan) << arrivePointLabel()
                                  << "已超预计运动时间仍无有效位置回包，第" << arriveResendCount << "次重发"
                                  << "阶段" << (arriveResendCount <= kPostTimeoutPhase1Resends ? 1 : 2)
                                  << "目标" << arriveTarget.x << arriveTarget.y
                                  << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                                  << "预计" << arriveExpectedMs << "ms 已过" << elapsedMs << "ms"
                                  << "无回包" << noFeedbackMs << "ms"
                                  << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                                  << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY)
                                  << "重发轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
                arriveStallSince.restart();
                arriveStallAccumMs = 0;
                resendArrivePoint();
                return;
            }
            qCCritical(lcScan) << arrivePointLabel() << "位置回包中断，停止扫查"
                               << "目标" << arriveTarget.x << arriveTarget.y
                               << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                               << "预计运动时间" << arriveExpectedMs << "ms 已过" << elapsedMs << "ms"
                               << "重发" << arriveResendCount << "次后仍无有效回包"
                               << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                               << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY)
                               << "检测轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
            scanCtrl->logCommDiagnostics(QString::fromUtf8("位置回包中断"));
            arriveActive = false;
            arriveManual = false;
            stopScan = true;
            arriveTimer->stop();
            arriveTimer->deleteLater();
            arriveTimer = nullptr;
            scanCtrl->on_end();          // 0x81 停止 + 0x80 断使能
            enableManualControls();
            return;
        }
        if (arriveStallPaused) {
            arriveStallPaused = false;
            arriveStallSince.restart();
            qCInfo(lcScan) << "位置回包恢复，继续卡滞判定 点" << currentPathIndex + 1
                           << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                           << "此前累计无进展" << arriveStallAccumMs << "ms";
        }

        // 距离明显在缩短视为正在运动，重置 stall 计时。
        // 阈值取 0.05mm：极慢速(<0.8mm/s)也不会被当成卡滞。
        if (arriveLastDist < 0 || arriveLastDist - dist > 0.05f) {
            arriveStallSince.restart();
            arriveStallAccumMs = 0;
        }
        arriveLastDist = dist;

        // ---- 防撞/堵转快速保护（独立于超时重发逻辑）----
        // 用“历史最小距离”衡量真实进展：被障碍挡住后回弹会让距离明显变大；
        // 顶住不动则历史最小距离长时间不刷新。
        // 仅在最近 kCollisionRecentFeedbackMs 内有有效位置回包时判定；
        // 回包间歇期重置进展计时，避免把通讯丢帧误判成堵转。
        const bool xRecent = !arriveCheckX
                || (xAgeMs >= 0 && xAgeMs <= kCollisionRecentFeedbackMs);
        const bool yRecent = !arriveCheckY
                || (yAgeMs >= 0 && yAgeMs <= kCollisionRecentFeedbackMs);
        if (!(xRecent && yRecent)) {
            arriveProgressSince.restart();
        } else {
            if (arriveBestDist < 0 || dist < arriveBestDist) {
                if (arriveBestDist < 0 || arriveBestDist - dist > 0.05f)
                    arriveProgressSince.restart();
                arriveBestDist = dist;
            }
        }
        const bool collisionCheckable = (xRecent && yRecent)
                && (arriveCheckX || arriveCheckY)
                && dist > 1.0f
                && elapsedMs > kCollisionStartGraceMs;
        const bool rebound = collisionCheckable && (dist - arriveBestDist > kCollisionReboundMm);
        const bool stalled = collisionCheckable && (arriveProgressSince.elapsed() >= kCollisionNoProgressMs);
        if (rebound || stalled) {
            qCCritical(lcScan) << arrivePointLabel() << "疑似碰撞/堵转，立即停止"
                               << (rebound ? "检测到回弹/反向移动" : "长时间无进展")
                               << "目标" << arriveTarget.x << arriveTarget.y
                               << "当前位置" << position.x << position.y
                               << "距离" << dist << "mm"
                               << "最好距离" << arriveBestDist << "mm"
                               << "无新进展" << arriveProgressSince.elapsed() << "ms"
                               << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                               << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY)
                               << "检测轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
            arriveActive = false;
            arriveManual = false;
            stopScan = true;
            if (arriveTimer) {
                arriveTimer->stop();
                arriveTimer->deleteLater();
                arriveTimer = nullptr;
            }
            scanCtrl->on_end();          // 0x81 停止 + 600ms 后 0x80 断使能
            enableManualControls();
            return;
        }

        // 判卡滞只看"有没有进展"，且只累计反馈正常的时间段：
        // 预计运动时间内阈值 1.0mm(2s) 且只重试不停机；
        // 超过预计运动时间后放宽到 0.5mm(未到达容差)，按两阶段节奏重发：
        // 第1阶段 200ms×5次 → 停等500ms → 第2阶段 100ms×10次 → 仍无进展才停机。
        const qint64 noProgressMs = arriveStallAccumMs + arriveStallSince.elapsed();
        const qint64 requiredMs = motionTimeUp
                ? postTimeoutRetryWaitMs(arriveResendCount) : kArriveStallMs;
        const float stallDist = motionTimeUp ? 0.5f : 1.0f;
        const bool noProgress = dist > stallDist && noProgressMs >= requiredMs;

        if (noProgress && !motionTimeUp) {
            // 预计运动时间内无进展：只重发当前点在测轴作为重试，不停机、不消耗重发预算
            ++scanResendTotal;
            qCWarning(lcScan) << arrivePointLabel() << "卡滞" << requiredMs / 1000.0
                              << "s 未靠近，运动预计时间内重试重发（不停机）"
                              << "目标" << arriveTarget.x << arriveTarget.y
                              << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                              << "无进展" << noProgressMs << "ms"
                              << "预计运动时间" << arriveExpectedMs << "ms 已过" << elapsedMs << "ms"
                              << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                              << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY)
                              << "重发轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
            arriveStallSince.restart();
            arriveStallAccumMs = 0;
            arriveStallPaused = false;
            resendArrivePoint();
            return;
        }

        if (noProgress && motionTimeUp) {
            if (arriveResendCount < kPostTimeoutMaxResends) {
                ++arriveResendCount;
                ++scanResendTotal;
                qCWarning(lcScan) << arrivePointLabel() << "已超预计运动时间仍卡滞"
                                  << requiredMs / 1000.0 << "s 未靠近，第" << arriveResendCount << "次重发"
                                  << "阶段" << (arriveResendCount <= kPostTimeoutPhase1Resends ? 1 : 2)
                                  << "目标" << arriveTarget.x << arriveTarget.y
                                  << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                                  << "无进展" << noProgressMs << "ms"
                                  << "预计运动时间" << arriveExpectedMs << "ms 已过" << elapsedMs << "ms"
                                  << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                                  << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY)
                                  << "重发轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
                arriveStallSince.restart();
                arriveStallAccumMs = 0;
                arriveStallPaused = false;
                resendArrivePoint();
                return;
            }
            // 两阶段共 15 次重发后仍然毫无进展：停机报警，不再静默跳点漏扫。
            qCCritical(lcScan) << arrivePointLabel() << "长时间未到位，停止扫查"
                               << "目标" << arriveTarget.x << arriveTarget.y
                               << "当前位置" << position.x << position.y << "距离" << dist << "mm"
                               << "预计运动时间" << arriveExpectedMs << "ms 已过" << elapsedMs << "ms"
                               << "无进展" << noProgressMs << "ms"
                               << "已重发" << arriveResendCount << "次"
                               << "X反馈" << posAgeText(lastPosRxX, hasPosRxX)
                               << "Y反馈" << posAgeText(lastPosRxY, hasPosRxY);
            // 虽然此刻反馈还在新鲜阈值内，但若被检测轴已经很接近停更，也打一份现场诊断
            if ((arriveCheckX && xAgeMs > 1000) || (arriveCheckY && yAgeMs > 1000))
                scanCtrl->logCommDiagnostics(QString::fromUtf8("长时间未到位(反馈接近停更)"));
            arriveActive = false;
            arriveManual = false;
            stopScan = true;
            arriveTimer->stop();
            arriveTimer->deleteLater();
            arriveTimer = nullptr;
            scanCtrl->on_end();          // 0x81 停止 + 0x80 断使能，确保轴不再顶着限位
            enableManualControls();
        }
    });
    arriveTimer->start();
}

QString MainWindow::arrivePointLabel() const
{
    return arriveManual ? QString::fromUtf8("手动回原")
                        : QString::fromUtf8("点%1").arg(currentPathIndex + 1);
}

// 重发当前点在测的物理轴运动指令：
// 只发给本次到位检测实际在等的轴，避免把静止轴设成控制器“主动轴”导致运动轴被降成心跳轮询。
void MainWindow::resendArrivePoint()
{
    const Point2D targetPhysical = pathPointToPhysicalTargets(arriveTarget);
    const uint32_t manualSpeed = static_cast<uint32_t>(
                ui->backOrigin_velocity->text().toDouble() * 6000.0);
    const uint32_t xMaxSpeed = arriveManual ? manualSpeed : axisCommandSpeed(true);
    const uint32_t yMaxSpeed = arriveManual ? manualSpeed : axisCommandSpeed(false);
    if (arriveCheckX) {
        scanCtrl->motorId  = 0x02;
        scanCtrl->runPosintion(mmToAngleControl(targetPhysical.x), xMaxSpeed);
    }
    if (arriveCheckY) {
        if (arriveCheckX) {
            const quint64 token = arriveToken;
            QTimer::singleShot(50, this, [this, targetPhysical, yMaxSpeed, token]() {
                if (!arriveActive || arriveToken != token) {
                    qCInfo(lcScan) << "重发: 到位监控已结束/切换，取消尚未发出的 Y 轴重发指令";
                    return;
                }
                scanCtrl->motorId  = 0x01;
                scanCtrl->runPosintion(mmToAngleControl(targetPhysical.y), yMaxSpeed);
            });
        } else {
            scanCtrl->motorId  = 0x01;
            scanCtrl->runPosintion(mmToAngleControl(targetPhysical.y), yMaxSpeed);
        }
    }
}


// 事件驱动的到位判定：每次拿到真实位置回包就比一次距离，命中立刻推进。
// 这样跟通讯节奏完全对齐，不会出现"等了几个 50ms 还没到位回包"的空等。
// 关键修复：只检测实际运动的轴，避免非运动轴的微小漂移导致误判。
void MainWindow::checkArrival()
{
    if (!arriveActive || (!arriveManual && stopScan) || !firstPosReceived) return;

    // 只检测需要运动的轴，避免非运动轴漂移影响判定
    float dist = 0.0f;
    bool xArrived = true;
    bool yArrived = true;
    
    if (ui->comboBox_2->currentIndex() == 0) {
        // 扫查轴是X，步进轴是Y
        if (arriveCheckX) {
            float dx = arriveTarget.x - position.x;
            xArrived = (std::fabs(dx) < 0.5f);
            dist += dx * dx;
        }
        if (arriveCheckY) {
            float dy = arriveTarget.y - position.y;
            yArrived = (std::fabs(dy) < 0.5f);
            dist += dy * dy;
        }
    } else {
        // 扫查轴是Y，步进轴是X
        if (arriveCheckX) {
            float dx = arriveTarget.y - position.x;
            xArrived = (std::fabs(dx) < 0.5f);
            dist += dx * dx;
        }
        if (arriveCheckY) {
            float dy = arriveTarget.x - position.y;
            yArrived = (std::fabs(dy) < 0.5f);
            dist += dy * dy;
        }
    }
    
    dist = std::sqrt(dist);
    
    // 需要检测的轴都到位才算到位
    if (xArrived && yArrived) {
        qCInfo(lcScan) << arrivePointLabel() << "到位, 误差" << dist << "mm, 耗时"
                       << arriveElapsed.elapsed() << "ms"
                       << "检测轴 X:" << arriveCheckX << "Y:" << arriveCheckY;
        arriveActive = false;
        const bool wasManual = arriveManual;
        arriveManual = false;
        if (arriveTimer) {
            arriveTimer->stop();
            arriveTimer->deleteLater();
            arriveTimer = nullptr;
        }
        // 每点到位立即落盘当前可信坐标（防止之后异常退出用旧坐标对齐）
        scanCtrl->saveTrustedPositionNow();
        if (wasManual) {
            // 手动回原到位：保持使能停在原点，恢复人工操作
            enableManualControls();
            return;
        }
        currentPathIndex++;
        sendNextPoint();
    }
}





void MainWindow::setStart(){

    qCInfo(lcUi) << "点击 开始, 自由运动" << ui->freeMotionCheck->isChecked();
    // 开始新流程前取消可能还在进行的回原到位监控/延迟回原指令/自由运动保护
    ++homeMotionSeq;
    arriveActive = false;
    arriveManual = false;
    if (arriveTimer) {
        arriveTimer->stop();
        arriveTimer->deleteLater();
        arriveTimer = nullptr;
    }
    ui->xAddBtn->setEnabled(false);

    ui->xSubBtn->setEnabled(false);

    ui->yAddBtn->setEnabled(false);

    ui->ySubBtn->setEnabled(false);

    ui->backOrigin_velocity->setEnabled(false);

    ui->jog_velocity->setEnabled(false);

    ui->setMOrigin->setEnabled(false);


    xlenght=ui->x_lenght->text().toFloat();
    ylenght=ui->y_lenght->text().toFloat();

    stopFreeMotion();
    step=ui->y_step->text().toFloat();

    stopScan=false;


    if (ui->freeMotionCheck->isChecked()) {
        startFreeMotion();
        qCInfo(lcScan) << "开始自由运动: X范围" << freeMotionRangeX << "Y范围" << freeMotionRangeY;
        if (!freeMotionActive) {
            qCWarning(lcScan) << "自由运动未启动: 扫查轴长和步进轴长都为 0";
            stopScan = true;
            enableManualControls();
        }
        saveseting();
        return;
    }

    path = generateBowScanPathDense(xlenght, ylenght, step);
    if(path.empty()) {
        qCWarning(lcScan) << "路径为空，未开始扫查: 检查扫查轴长/步进轴长/步进长度";
        stopScan = true;
        enableManualControls();
        return;
    }
    // 启动扫描前重置位置接收标志，强制等到一次新的真实位置回包再判到位，
    // 防止用上一次残留的 position 误判 path[0]=(0,0) 已到位。
    firstPosReceived = false;

    qCInfo(lcScan) << "开始扫查: 扫查轴" << ui->comboBox_2->currentText()
                   << "扫查轴长" << xlenght << "步进轴长" << ylenght << "步进" << step
                   << "扫查速度" << ui->sweepSpeed->text() << "步进速度" << ui->stepSpeed->text()
                   << "自动回原" << ui->autoBackOriginCheck->isChecked()
                   << "循环" << ui->loopScanCheck->isChecked()
                   << "X反向" << ui->invertXCheck->isChecked() << "Y反向" << ui->invertYCheck->isChecked()
                   << "起始位置" << position.x << position.y;
    if (!(ui->sweepSpeed->text().toDouble() > 0.0))
        qCWarning(lcScan) << "扫查速度 <= 0，电机可能不动，随后会出现卡滞重发/停机报警";
    scanElapsed.start();
    scanResendTotal = 0;

    currentPathIndex = 0;
    sendNextPoint();


    saveseting();

}

void MainWindow::enableManualControls()
{
    ui->xAddBtn->setEnabled(true);
    ui->xSubBtn->setEnabled(true);
    ui->yAddBtn->setEnabled(true);
    ui->ySubBtn->setEnabled(true);
    ui->backOrigin_velocity->setEnabled(true);
    ui->jog_velocity->setEnabled(true);
    ui->setMOrigin->setEnabled(true);
}

void MainWindow::scanEnd(){
    const qint64 usedMs = scanElapsed.isValid() ? scanElapsed.elapsed() : 0;
    qCInfo(lcUi) << "点击 结束, 当前点" << currentPathIndex << "/" << path.size()
                 << "位置" << position.x << position.y
                 << "本轮用时" << usedMs / 1000.0 << "s"
                 << "卡滞重发" << scanResendTotal << "次";
    if (arriveManual)
        qCInfo(lcScan) << "结束: 打断手动回原监控，停止电机并恢复点动/人工操作";
    else if (arriveActive)
        qCInfo(lcScan) << "结束: 打断当前点位到位监控";
    if (freeMotionActive)
        qCInfo(lcScan) << "结束: 打断自由运动";
    stopScan=true;
    stopFreeMotion();
    arriveActive = false;
    arriveManual = false;
    ++homeMotionSeq;

    if(arriveTimer){
        arriveTimer->stop();
        arriveTimer->deleteLater();
        arriveTimer = nullptr;
    }

    scanCtrl->on_end();

    ui->xAddBtn->setEnabled(true);

    ui->xSubBtn->setEnabled(true);

    ui->yAddBtn->setEnabled(true);

    ui->ySubBtn->setEnabled(true);

    ui->backOrigin_velocity->setEnabled(true);

    ui->jog_velocity->setEnabled(true);

    ui->setMOrigin->setEnabled(true);
}



void MainWindow::setMOrigin(){

    qCInfo(lcUi) << "点击 设置零点, 当前界面位置" << position.x << position.y;

    scanCtrl->on_setOriginBtn_clicked();
    saveseting();
}

























