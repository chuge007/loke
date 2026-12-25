#ifndef SCANCONTROLABSTRACT_H
#define SCANCONTROLABSTRACT_H

#include <QObject>
#include <QDoubleValidator>
#include <QPointF>
#include <QTimer>
#include <QQueue>
#include <QPair>
#include <QSettings>

#include <QTcpSocket>


enum AxisJog{       //寸动
    NotAxisJog = 0,
    XJogAdd,
    XJogSub,
    YJogAdd,
    YJogSub,
    ZJogAdd,
    ZJogSub,
    RJogAdd,
    RJogSub,

    XJogAddPressed ,
    XJogAddReleased,
    XJogSubPressed ,
    XJogSubReleased,
    YJogAddPressed ,
    YJogAddReleased,
    YJogSubPressed ,
    YJogSubReleased,
    ZJogAddPressed ,
    ZJogAddReleased,
    ZJogSubPressed ,
    ZJogSubReleased,
    RJogAddPressed ,
    RJogAddReleased,
    RJogSubPressed ,
    RJogSubReleased,
};


class ScanControlAbstract : public QObject
{
    Q_OBJECT

public:
    explicit ScanControlAbstract(QObject *parent = nullptr) : QObject(parent){}
    virtual ~ScanControlAbstract() {}

    virtual void setModbusTcpIP(QString ip)  = 0;   //设置IP
    virtual void setModbusPort(int port)  = 0;      //设置端口

    //virtual QPointF currentPosition() const  = 0;   //当前位置

    virtual void runPosintion(int64_t angleControl, uint32_t maxSpeed)=0;

    float speed=0;
    uint8_t motorId = 0x01;   // 电机ID = 1号电机

    bool pushsend=false;

    // 轴方向反转：UI 上勾选后，点动按键速度符号也跟着翻一次，
    // 让"X+"按钮永远对应屏幕坐标的 +X 方向，避免反转后还要心算。
    bool invertXAxis=false;
    bool invertYAxis=false;

public slots:
    virtual void init() = 0;   //初始化设置

    virtual void on_connectBtn_clicked() = 0;       //连接服务

    virtual void  updataCurrentPos()=0;
    //点动
    virtual void on_xAddBtn_pressed() = 0;  //X+
    virtual void on_xAddBtn_released() = 0;
    virtual void on_xSubBtn_pressed() = 0;  //X-
    virtual void on_xSubBtn_released() = 0;
    virtual void on_yAddBtn_pressed() = 0;  //Y+
    virtual void on_yAddBtn_released() = 0;
    virtual void on_ySubBtn_pressed() = 0;  //Y-
    virtual void on_ySubBtn_released() = 0;

    virtual void on_start()=0;
    virtual void on_stop()=0;
    virtual void on_end()=0;
    virtual void on_alarmReset()=0;
    virtual void on_backZero()=0;
    virtual void on_setOriginBtn_clicked()=0;

    // 断使能/松开电机：默认不支持；汇川控制器按协议发 0x80(电机关闭)，电机可手推
    virtual void releaseMotors() {}

    // 因位置回包异常（回包丢失/被改写）停扫时输出现场诊断：
    // 连接/总线统计、本机网卡、WiFi 状态、到网关的 ping 结果。
    virtual void logCommDiagnostics(const QString &reason) { Q_UNUSED(reason); }

    // 把当前可信坐标立即落盘（每点到位/手动回原到位时调用），
    // 避免异常退出/断电后位置记忆过期。
    virtual void saveTrustedPositionNow() {}

signals:
    void tcpStateChange(bool connected);
    void positionChangex(float posx);                   //轴位置变化
    void positionChangey(float posy);


};

#endif // SCANCONTROLABSTRACT_H
