#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QDoubleValidator>
#include <QCheckBox>
#include <QElapsedTimer>
#include <QTimer>



#include "scancontrolhuichuan.h"

struct Point2D {
    float x;
    float y;
};

// 每次点击“连接”前调用：确保 WLAN 自动配置开启、TS_F1_8825 自动连接、
// 其它已保存 Wi-Fi 改为手动连接，并把无线网卡电源模式设为最高性能。
void enforceWifiForGatewayConnect();

namespace Ui {
class MainWindow;
}

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

    int currentPathIndex = 0;
    std::vector<Point2D> path;
    QTimer* arriveTimer = nullptr;

    bool stopScan = true;   // 上电默认“未在扫查”，避免未初始化时被误读

    // ---- 事件驱动到位检测 ----
    // 不再用 50ms 轮询比较位置，改成：每次 updatePosition* 收到真实位置回包
    // 后立刻调用 checkArrival()，到位/超时就推进；arriveTimer 只是兜底超时器。
    bool firstPosReceived = false;
    bool arriveActive = false;
    bool arriveManual = false;   // true=手动回原防撞/到位监控(不推进扫查路径)
    quint64 arriveToken = 0;     // 每次到位监控/停止递增，用于取消 50ms 延迟补发指令
    Point2D arriveTarget = {0, 0};
    bool arriveCheckX = false;  // 是否检测X轴到位
    bool arriveCheckY = false;  // 是否检测Y轴到位
    QElapsedTimer arriveElapsed;
    int arriveResendCount = 0;
    float arriveLastDist = -1.0f;
    QElapsedTimer arriveStallSince;
    // 被检测轴最近一次“有效位置回包”（被接受的位置更新）时刻：
    // 用来区分“电机没动”和“回包丢失/被网关改坏”，后者不能算卡滞。
    QElapsedTimer lastPosRxX;
    QElapsedTimer lastPosRxY;
    bool hasPosRxX = false;
    bool hasPosRxY = false;
    qint64 arriveStallAccumMs = 0;   // 反馈正常期间已累计的“无进展”时长
    bool arriveStallPaused = false;  // 当前是否因反馈停更而暂停卡滞判定
    // 本点预计运动时间(距离/速度 + 余量)：未超过前拿不到位置回包只重试不停机；
    // 超过后才按“2s 无进展/无回包 -> 重发最多2次 -> 停机”的重试节奏处理。
    qint64 arriveExpectedMs = 0;
    bool arriveExpectedReached = false;
    // 防撞/堵转快速保护：用“历史最小距离”衡量真实进展，回弹(远离目标)或 1s 无进展立即停机
    QElapsedTimer arriveProgressSince;  // 距上次刷新历史最小距离(真正靠近目标)的时间
    float arriveBestDist = -1.0f;      // 本点已到达过的历史最小距离
    void checkArrival();
    void resendArrivePoint();        // 重发当前点在测的物理轴运动指令
    QString arrivePointLabel() const; // 日志标签：扫查点位/手动回原

    // 自由运动防撞/堵转保护（与扫查防撞同一套阈值）
    QTimer *freeGuardTimer = nullptr;
    QElapsedTimer freeGraceX, freeGraceY;
    QElapsedTimer freeProgressX, freeProgressY;
    float freeBestDistX = -1.0f;
    float freeBestDistY = -1.0f;
    void startFreeMotionGuard();
    void checkFreeMotionGuard();
    void resetFreeAxisGuard(bool isX);

    // 手动回原/自动回原下发 0 目标：返回本次下发序号，用于取消尚未执行的延迟 Y 指令
    quint64 homeMotionSeq = 0;
    quint64 issueHomeMotion();

    // 扫查过程统计，扫查结束时输出一行汇总
    QElapsedTimer scanElapsed;
    int scanResendTotal = 0;      //卡滞重发次数
    void enableManualControls();

    bool freeMotionActive = false;
    bool freeMotionAxisXEnabled = false;
    bool freeMotionAxisYEnabled = false;
    float freeMotionRangeX = 0.0f;
    float freeMotionRangeY = 0.0f;
    float freeMotionTargetX = 0.0f;
    float freeMotionTargetY = 0.0f;

    uint32_t axisCommandSpeed(bool isXAxisCommand) const;
    Point2D pathPointToPhysicalTargets(const Point2D& point) const;
    void sendXAxisUiTarget(double targetUiX, uint32_t maxSpeed);
    void sendYAxisUiTarget(double targetUiY, uint32_t maxSpeed);
    void startFreeMotion();
    void stopFreeMotion();
    void checkFreeMotionX();
    void checkFreeMotionY();
    void sendNextPoint();
    void startArriveCheck(Point2D target, bool checkX, bool checkY, bool manual = false);

    std::vector<Point2D> generateBowScanPathDense(
            float xLength,
            float yLength,
            float yStep
        );


    QSettings *settings;

    float xlenght;
    float ylenght;
    float step;

    Point2D position = {0, 0};


private:
    void initWidget();
    void connectFun();
    void saveseting();
private slots:

    void scanEnd();

    void on_connectBtn_clicked();

    void updatePosition(float pos);
    void updatePosition2(float pos);
    void setMOrigin();

    void setStart();
    void on_backZero();

    void backOrigin_velocity();
    void jog_velocity();

private:
    Ui::MainWindow *ui;

    ScanControlAbstract *scanCtrl;

};

#endif // MAINWINDOW_H
