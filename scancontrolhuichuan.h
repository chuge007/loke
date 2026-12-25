#ifndef ScanControlHuiChuan_H
#define ScanControlHuiChuan_H

#include "scancontrolabstract.h"
#include <QMutex>
#include <QTcpSocket>
#include <QElapsedTimer>

class ScanControlHuiChuan : public ScanControlAbstract
{
    Q_OBJECT

public:
    explicit ScanControlHuiChuan(QObject *parent = nullptr);
    ~ScanControlHuiChuan();

    void setModbusTcpIP(QString ip) { PlcIP = ip;}   //设置IP
    void setModbusPort(int port) { PlcPort = port;}   //设置端口


public slots:
    void init();

    void on_connectBtn_clicked();

    void on_setOriginBtn_clicked();     //设置起点

    //点动
    void on_xAddBtn_pressed();  //X+
    void on_xAddBtn_released();
    void on_xSubBtn_pressed();  //X-
    void on_xSubBtn_released();
    void on_yAddBtn_pressed();  //Y+
    void on_yAddBtn_released();
    void on_ySubBtn_pressed();  //Y-
    void on_ySubBtn_released();

    void runPosintion(int64_t angleControl, uint32_t maxSpeed);

    void on_start();
    void on_stop();
    void on_end();
    void on_alarmReset();
    void on_backZero();
    void releaseMotors();          //断使能：0x80 电机关闭，电机可手推
    void logCommDiagnostics(const QString &reason) override;   //停扫现场诊断快照
    void ensureMotorRunning(quint8 motorId);   //0x88：电机关闭状态下发运动指令前恢复运行
    void saveTrustedPositionNow() override;    //把当前可信坐标立即落盘

    void processFrame(const QByteArray& frame);
    void processFrame92(const QByteArray& frame);
    void parseAngleByChecksum();   //容错解析：不依赖0x3E帧头，用DATA_SUM锚定角度
    void dispatchAxisMm(uint8_t axisId, double mm, bool strictAxis);  //带跳变过滤的位置派发
    quint8 calculateChecksum(const QByteArray &data);


private:
        QMutex mutex;
        AxisJog lastAxisJog = AxisJog::NotAxisJog;

private slots:
    void performTasks();
    void tryAutoReconnect();          //意外断线后自动重连




private:


    void releaseMotorsDirect(const char* reason, bool waitForSend = false);   //链路异常时绕开队列直接写 0x80

    // 0x80(电机关闭)会让驱动器丢掉多圈计数，0x92 只剩本圈角度，
    // 读数整体平移，之后 0xA4 的绝对目标就整体错位（表现为点“回原”不动、直接变 0）。
    // 实测 0x95 写回多圈角度在该驱动器上不生效，改用软件侧偏移对齐：
    //   软件坐标 = 驱动器读数 + posOffset，0x80 后拿到第一帧新读数重建 offset。
    void rememberPositionBeforeOff(quint8 motorId);            //发 0x80 前记下软件坐标
    void anchorPositionReference(quint8 axisId, double rawMm); //用新读数重建 offset
    void savePositionMemory();
    void loadPositionMemory();
    void dropPendingMotorOff(quint8 motorId);       //发运动指令前丢掉该轴还没发出的 0x80
    void clearPendingMotions(const char* reason);    //取消暂存的位置目标(0x80 后待坐标对齐)
    // 0x80/0x81/0x19/0x76 等指令写出后的统一轴状态清理（目标/指令窗口/暂存目标/点动跟踪）
    // motorId: 0=全部轴, 1=Y, 2=X
    void resetAxisMotionState(quint8 motorId, const char* reason);
    void cancelZeroWait(const char* reason);         //取消正在等待电机停稳的设零流程
    void executeZeroSequence();                      //确认停稳后真正下发 0x19/0x76 设零序列
    void checkJogCollision();                        //点动速度模式下的堵转/碰撞保护
    void checkStopSettle();                          //结束停机后等位置停稳再发 0x80 断使能

    bool isMotionActive() const;    // 运动中高频轮询判定：任一轴在运动
    bool isAxisMotionActive(quint8 axisId) const; // 单轴是否处于运动中(有未到达目标/指令窗口/位置在变)
    void updataCurrentPos();        //更新当前点位置
    void perfromJogTasks();         //点动
    bool jogAllowed(const char* action);   //点动前置检查，被拒时写日志说明原因

    // 所有发往网关的帧统一走这里排队，由 performTasks 串行发出，
    // 避免控制指令和 0x92 位置查询在半双工总线上撞帧导致位置回包丢失。
    void enqueueFrame(const QByteArray& frame, bool urgent = false);
    bool writeFrame(const QByteArray& frame);
    void resetBusState();
    void reportStats();             //周期输出通讯健康统计



private:
    QTcpSocket *tcpSocket = nullptr;
    QString PlcIP;
    int PlcPort = 502;
    QSettings *settings = nullptr;
    QTimer *timer = nullptr;
    QByteArray rxBuffer;

    QQueue<QByteArray> txQueue;     //待发送帧队列(控制指令优先于位置查询)
    QElapsedTimer busIdle;          //距上一次发帧/收到位置回包的时间
    QElapsedTimer posReplyWait;     //当前位置查询已等待时间
    QElapsedTimer sinceMotionCmd;   //距最近一次运动指令(0xA4/0xA2)发出的时间
    QElapsedTimer sinceLastTxFrame; //距最近一次成功写出的 TCP 帧
    QElapsedTimer sinceLastCtrlFrame; //距最近一次控制指令(非0x92)写出，限制控制后立即抢总线查询
    QElapsedTimer sinceLastRxBytes; //距最近一次收到任何 TCP 字节
    QByteArray lastRxSample;        //最近一次收到的原始 TCP 字节(截断，仅用于诊断日志)
    QElapsedTimer sinceOtherAxisQuery;  //距上次为“另一轴心跳”让出总线的时间
    // 每轴运动状态(索引 1=Y, 2=X)：支持两轴同时运动时都保持高频轮询
    QElapsedTimer sinceAxisCmd[3];      //该轴最近一次运动指令(0xA4/0xA2)发出时间
    QElapsedTimer sinceAxisMove[3];     //该轴位置最近一次明显变化(>0.05mm)时间
    QElapsedTimer sinceAxisStop[3];     //该轴最近一次停止/断使能/设零指令写出时间
    bool axisStopSettled[3] = {true, true, true}; //停止后是否已收到过一帧位置重新同步
    bool axisHasTarget[3] = {false, false, false}; //位置模式目标尚未到达
    double axisTargetSwMm[3] = {0.0, 0.0, 0.0};    //位置模式目标(软件坐标 mm)
    quint8 nextActiveQueryAxis = 2;     //两轴同时运动时交替查询的下一个轴
    int rejectCountX = 0;           //X 连续跳变拒绝次数
    int rejectCountY = 0;           //Y 连续跳变拒绝次数

    // 单轴通讯统计：窗口计数在每次 reportStats 后清零
    struct AxisStats {
        int queries = 0;            //发出的位置查询
        int replies = 0;            //按时收到的回包
        int timeouts = 0;           //超时次数
        int late = 0;               //迟到/多余回包
        int rejects = 0;            //被跳变/量程过滤丢掉的值
        int badReplies = 0;         //窗口内：超时前收到了字节但无法解析(疑回包被改坏)
        int noReply = 0;            //窗口内：超时且完全没收到任何字节
        int timeoutStreak = 0;      //连续超时(不随窗口清零)
        bool timeoutWarned = false; //本 10s 窗口内是否已对该轴打印过连续超时告警(限频)
        qint64 cumBadReplies = 0;   //本次连接累计：收到字节但无法解析
        qint64 cumNoReply = 0;      //本次连接累计：完全无回包
        QElapsedTimer sinceUpdate;  //距上一次被接受的位置
    };
    AxisStats statX;
    AxisStats statY;
    AxisStats& axisStat(uint8_t axisId) { return axisId == 2 ? statX : statY; }
    QElapsedTimer statWindow;       //统计窗口计时
    QElapsedTimer connectedSince;   //本次连接建立时刻，断线时用于计算连接保持时长
    int statCmdFrames = 0;          //窗口内发出的控制指令帧
    int statWriteFails = 0;         //窗口内写 socket 失败
    int statQueueDrops = 0;         //窗口内队列溢出丢弃
    int statQueuePeak = 0;          //窗口内队列峰值
    int statJunkBytes = 0;          //窗口内丢弃的非位置字节(含指令应答)
    // 位置回包解析层级命中数：L1=完整帧，L2/L3=被吃掉帧头/截断的残帧。
    // 网关真正透明时 L2/L3 恒为 0，这两项是网关配置是否正确的直接证据。
    int statParseL1 = 0;
    int statParseL2 = 0;
    int statParseL3 = 0;
    // 本次连接累计解析计数（不随 10 秒窗口清零），用于诊断时算“透传透明度”
    qint64 cumParseL1 = 0;
    qint64 cumParseL2 = 0;
    qint64 cumParseL3 = 0;
    int statL3OffsetMax = 0;        //L3 命中时最大丢头偏移(字节)
    // 回包延迟/网络波动统计：每次查询发出 → 第一次收到字节的耗时，保留最近 16 次
    bool replyRxCaptured = false;   //本次查询是否已记录过首包延迟
    QList<qint64> recentReplyLatencies;
    // 最近 3 次收到的原始 RX 字节（>=8字节的块，截断 24 字节），诊断时看坏帧形态
    QList<QByteArray> recentRxSamples;
    bool userDisconnect = false;    //是否为操作员主动断开
    bool handlingSocketError = false;   //socket 错误处理中，防止嵌套错误递归
    bool motorOffX = true;          //X 轴处于 0x80 电机关闭状态（上电未知，先按关闭处理）
    bool motorOffY = true;          //Y 轴处于 0x80 电机关闭状态

    // ---- 位置基准对齐：0x80 清多圈后读数整体平移，用 offset 把两套坐标接回去 ----
    double posOffsetX = 0;          //软件坐标 = 驱动器读数 + posOffset
    double posOffsetY = 0;
    double savedSwX = 0;            //断使能那一刻的软件坐标，用于重建 offset
    double savedSwY = 0;
    bool   anchorPendingX = false;  //下一帧位置读数用于重建 offset
    bool   anchorPendingY = false;
    QElapsedTimer sinceMotorOff;    //0x80 写出时刻：更早的在途回包还是旧坐标，不能拿来对齐
    double absMemX = 0;             //软件侧最后可信坐标(落盘，重启后据此对齐)
    double absMemY = 0;
    bool absMemValidX = false;
    bool absMemValidY = false;
    // 0x80 断使能后坐标基准尚未对齐(anchorPending)期间收到的位置目标先暂存，
    // 等 anchorPositionReference 重建 offset 后再按新坐标下发，避免用旧 offset 发错目标
    bool hasPendingMotion[3] = {false, false, false};
    int64_t pendingAngleControl[3] = {0, 0, 0};
    uint32_t pendingMaxSpeed[3] = {0, 0, 0};
    quint64 motionCommandSeq = 0;   // 运动指令序号：用于取消 on_end 后延迟的 0x80 断使能

    // 启动/重连后首帧位置与记忆坐标比对：驱动器在程序外断电重启会清掉多圈计数
    bool startupBaselineCheckX = false;
    bool startupBaselineCheckY = false;
    // 上次落盘时该轴是否处于静止(无目标且位置稳定)：仅静止时启动位置不符才按记忆坐标重新锚定，
    // 避免程序在运动中被强杀后把正常走到的位置误当驱动器重启而回锚。
    bool savedIdleX = false;
    bool savedIdleY = false;

    // 可信坐标定时落盘：防止强杀/断电后位置记忆过期
    QTimer *positionSaveTimer = nullptr;

    // 结束停机后的断使能前停稳确认：0x81 停止后不能立刻/固定延时发 0x80，
    // 必须等两轴都收到新位置回包并连续稳定后才发，否则会把运动中的旧坐标记下来重建 offset。
    bool stopSettleActive = false;
    quint64 stopSettleEndSeq = 0;
    quint64 stopSettleSeqX = 0;
    quint64 stopSettleSeqY = 0;
    QElapsedTimer stopSettleElapsed;
    QElapsedTimer stopSettleStableSince;
    double stopSettleRefX = 0.0;
    double stopSettleRefY = 0.0;

    // 设置零点前的停稳确认：先等位置稳定再下发 0x19/0x76，避免把滑行位置设成零点
    QTimer *zeroWaitTimer = nullptr;
    bool zeroWaitActive = false;
    QElapsedTimer zeroWaitElapsed;
    QElapsedTimer zeroStableSince;
    double zeroRefX = 0.0;
    double zeroRefY = 0.0;
    // 每次接受位置回包递增：设零等待期间必须看到两轴都出现了点击之后的新回包
    quint64 posUpdateSeqX = 0;
    quint64 posUpdateSeqY = 0;
    quint64 zeroClickSeqX = 0;
    quint64 zeroClickSeqY = 0;

    // 点动(0xA2 速度模式)堵转/碰撞监测
    int jogAxisId = 0;              // 0=未点动, 1=Y, 2=X
    int jogSpeedSign = 1;           // 点动速度符号(电机坐标)：>0 位置应增大
    bool jogCollisionStopped = false;
    bool jogHasPos = false;
    double jogBestPos = 0.0;
    QElapsedTimer jogElapsed;
    QElapsedTimer jogProgressSince;

    QTimer *reconnectTimer = nullptr;   //意外断线后的重连定时器
    QTimer *connectTimeoutTimer = nullptr;  //单次连接超时；复用定时器，避免旧回调误伤新连接
    int reconnectAttempts = 0;          //连续自动重连次数
    int lastWifiResetAttempt = -1;      //上次因重连失败而重置 Wi-Fi 的次数
    // 连接有效性校验：TCP 建立后 kConnVerifyMs 内必须收到网关数据，
    // 否则判定连接无效(如被代理 TUN 接管/Wi-Fi 未连上)，主动断开并计入重连失败。
    QTimer *connVerifyTimer = nullptr;
    bool connValidated = false;         //本次连接是否已收到过网关数据
    bool connectionRejected = false;    //本次连接是被校验逻辑主动判无效断开的
    QElapsedTimer sinceWifiResetAttempt; //距上次因 WLAN 断开而尝试重连 Wi-Fi 的时间(限频)
    void scheduleReconnect(const char* reason);



    void sendCommandTcp(quint8 motorId, int speedValue,int cmd);

    bool isAxisStop = false;    //轴停止状态
    bool updateCurPos = false;  //更新轴位置
    bool isEndScan = false;     //结束扫查标志位
    bool isJogDone = false;     //点动完成标志位

    bool isRunTarget = false;   //执行目标点

    bool isSocketSignalConnected = false;  //socket信号是否已连接(防止重复connect)

    uint8_t lastQueriedAxisId = 2;  //最近一次查询的轴ID(用于容错解析时判断x/y)
    bool waitingPosReply = false;   //是否有位置查询在等待回包
    bool queryXNext = true;         //下次优先查询X轴
    int missedPosReplyCount = 0;    //位置查询超时计数
    bool hasLastX = false;          //是否已收到过有效x角度
    bool hasLastY = false;          //是否已收到过有效y角度
    double lastXmm = 0;             //上次有效x位置(mm)，用于跳变过滤
    double lastYmm = 0;             //上次有效y位置(mm)



    QQueue<QPair<QString, float>> tasks;    //任务列表

    AxisJog axisInch = AxisJog::NotAxisJog;      //寸动
    AxisJog  axisJog = AxisJog::NotAxisJog;      //点动

};

#endif // ScanControlHuiChuan_H
