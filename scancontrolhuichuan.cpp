#include "ScanControlHuiChuan.h"
#include "locke_log.h"

#include <QDebug>
#include <qwidget.h>
#include <QDebug>
#include <qwidget.h>
#include <QMessageBox>
#include <QTimer>
#include <QProgressDialog>
#include <QCoreApplication>
#include <QTcpSocket>
#include <QNetworkProxy>
#include <QNetworkInterface>
#include <QElapsedTimer>
#include <QProcess>

namespace {
// 调度节拍：10ms 检查一次，真正的发送节奏由下面的间隔控制
constexpr int kTickMs          = 10;
// 控制指令之间至少留出的总线空闲时间，给网关转发和电机应答留余量。
// 9600bps 下 1 字节约 1.04ms：A4 命令 18 字节约 19ms，回显又 19ms，
// 间隔必须大于 38ms，否则下一帧会和回显撞在总线上。
constexpr int kBusGapMs        = 60;
// 运动中位置查询(0x92)与上一帧的间隔：一问一答完成(或超时)后才发下一帧，
// 这里只留很短的转向/网关缓冲间隔，用更高频查询抵消网络偶发丢帧。
constexpr int kPollGapMs       = 20;
// 控制指令写出后到下一帧位置查询之间的最小间隔(避开 485 回显/应答尾帧)，
// 查询可以快，但不能贴在控制指令后面抢总线。
constexpr int kCtrlToPollGapMs = 60;
// 电机要求轮询频率 <= 1 kHz(1000 Hz)。位置查询一问一答结束才发下一帧，
// 实际频率受网关往返约 80~95ms 限制(约 7~9Hz/轴)，远低于 1kHz；
// 这里做编译期兜底，避免以后把间隔改小到违规。
static_assert(kPollGapMs >= 2 && kBusGapMs >= 2, "位置轮询频率必须 <= 1kHz: 间隔不能小于 2ms");
// 位置查询等待回包的超时：实测正常查询到首包约 75~95ms，取 220ms 留 2 倍余量，
// 同时比原 300ms 更快释放总线重试，提高丢帧时拿到有效位置的机会。
constexpr int kPosReplyTimeout = 220;
// 等待位置回包期间若已收到字节(>=8)但静默这么久仍解析不出位置帧，
// 说明回包帧头被改坏/无法恢复：提前结束本次等待并释放总线，提升坏回包时的轮询重试频率
constexpr int kBadReplyQuietMs = 50;
// 连接建立后的数据验证时间：这段时间内必须收到网关任何数据，否则判为无效连接
constexpr int kConnVerifyMs = 3000;
// 跳变过滤连续拒绝这么多次后，认为是真实位置变化，强制接受
constexpr int kMaxJumpRejects  = 3;
// 发送队列上限，防止断线期间无限堆积
constexpr int kMaxTxQueue      = 32;
// 通讯统计输出周期；窗口内有异常时立即按 WARN 输出
constexpr int kStatIntervalMs  = 10000;
// 某轴超过这么久没有被接受的位置，视为位置停更
constexpr int kStaleMs         = 2000;
// 连续超时达到这个次数开始告警
constexpr int kTimeoutWarnStreak = 3;
// 空闲(没有运动指令)时的位置查询间隔：待机时降低轮询频率，减轻网关与 485 压力
constexpr int kIdleGapMs          = 300;
// 运动指令发出后，这段时间内按“运动中”高频轮询
constexpr int kActiveHoldMs       = 2500;
// 运动指令刚发出后的静默窗口：先让驱动器启动，别立刻抢总线做位置查询
constexpr int kCmdQuietMs         = 120;
// 非运动轴的保底刷新间隔(心跳)，避免静止轴位置长时间不更新；
// 网络有丢帧时多给几次采样机会，减少步进轴切回运动时位置长时间陈旧。
constexpr int kOtherAxisRefreshMs = 500;
// 0x80 写出后要等这么久才拿回包重建坐标偏移：更早的在途回包还是旧坐标
constexpr int kAnchorGuardMs = 250;
// 位置回包的合理性上限：只拦明显离谱的解析错位，不是行程限制。
// 实际行程由界面轴长决定，这里必须远大于任何可能的导轨长度。
constexpr double kMaxPlausibleMm = 100000.0;

// 设置零点前确认电机停稳：位置连续 400ms 无变化且回包新鲜才算停稳，4s 内确认不了就放弃
constexpr qint64 kZeroStableMs       = 400;
constexpr qint64 kZeroFreshMs        = 1800;
constexpr qint64 kZeroWaitTimeoutMs  = 6000;
// 结束停机后断使能前的停稳确认：两轴都要在结束后收到新回包，且连续 500ms 位置无变化，
// 才允许发 0x80 记录当前可信坐标并重建 offset；5s 确认不到就暂不断使能，避免零点偏移。
constexpr qint64 kStopSettleStableMs = 500;
constexpr qint64 kStopSettleFreshMs  = 1200;
constexpr qint64 kStopSettleTimeoutMs = 5000;
constexpr double kStopSettleEpsMm    = 0.05;
// 点动(0xA2 速度模式)堵转/碰撞保护：阈值与扫查防撞保持一致，避免误判
constexpr qint64 kJogCollisionGraceMs          = 1500;
constexpr qint64 kJogCollisionNoProgressMs     = 1500;
constexpr qint64 kJogCollisionRecentFeedbackMs = 800;
constexpr double kJogCollisionReboundMm        = 2.0;
// 驱动器独立掉电/重启检测：
//   - 电机使能且无运动指令时位置不可能自己突变超过 2mm(即为多圈计数清零/外力)；
//   - 启动/重连后首帧与上次可信坐标不符超过 2mm，提示疑似驱动器断电重启。
constexpr double kBaselineJumpAlarmMm = 2.0;
constexpr qint64 kIdleJumpGuardMs     = 1200;

// 把发出的帧翻译成可读文字，日志里直接看出发了什么、给哪个轴、目标多少
QString describeFrame(const QByteArray& f)
{
    if (f.size() < 5) return QString("短帧 %1").arg(QString(f.toHex(' ').toUpper()));
    const quint8 cmd = quint8(f[1]);
    const quint8 id  = quint8(f[2]);
    const QString axis = (id == 2) ? "X" : (id == 1) ? "Y" : QString("ID%1").arg(id);
    auto le = [&f](int from, int bytes) {
        qint64 v = 0;
        for (int i = 0; i < bytes; ++i) v |= qint64(quint8(f[from + i])) << (8 * i);
        return v;
    };
    QString text;
    switch (cmd) {
    case 0xA4:
        if (f.size() >= 18)
            text = QString("位置控制 电机坐标=%1mm 限速=%2mm/s")
                   .arg(le(5, 8) / 6000.0, 0, 'f', 2)
                   .arg(quint32(le(13, 4)) / 6000.0, 0, 'f', 2);
        else text = "位置控制(帧长异常)";
        break;
    case 0xA2:
        if (f.size() >= 10)
            text = QString("速度控制 %1mm/s").arg(qint32(le(5, 4)) / 6000.0, 0, 'f', 2);
        else text = "速度控制(帧长异常)";
        break;
    case 0x81: text = "停止"; break;
    case 0x19: text = "当前位置写为零点"; break;
    case 0x76: text = "电机重启"; break;
    case 0x9B: text = "清除报警"; break;
    case 0x92: text = "读位置"; break;
    case 0x80: text = "电机关闭(断使能)"; break;
    case 0x88: text = "电机运行(恢复使能)"; break;
    case 0x95:
        if (f.size() >= 10)
            text = QString("写多圈角度=%1mm(写RAM)").arg(qint32(le(5, 4)) / 6000.0, 0, 'f', 3);
        else text = "写多圈角度(帧长异常)";
        break;
    default:   text = QString("cmd=0x%1").arg(cmd, 2, 16, QChar('0')); break;
    }
    return QString("%1轴 %2").arg(axis, text);
}

// 网关 TCP 服务卡死后，只有 Wi-Fi 链路重连才能让它重新接受连接。
// 这里解析当前 SSID/接口名，执行 disconnect + connect，把现场的人工操作自动化。
bool resetWifiLink()
{
    QProcess p;
    p.start("netsh", QStringList() << "wlan" << "show" << "interfaces");
    if (!p.waitForStarted(2000) || !p.waitForFinished(4000)) {
        p.kill();
        qCWarning(lcBus) << "重置 Wi-Fi 失败: netsh 无法执行";
        return false;
    }
    const QString out = QString::fromLocal8Bit(p.readAllStandardOutput());
    QString ssid;
    QString iface;
    for (const QString &line : out.split(QLatin1Char('\n'))) {
        const int colon = line.indexOf(QLatin1Char(':'));
        if (colon < 0)
            continue;
        const QString key = line.left(colon).trimmed();
        const QString val = line.mid(colon + 1).trimmed();
        // 注意不能匹配到 BSSID
        if (key.compare(QStringLiteral("SSID"), Qt::CaseInsensitive) == 0 && ssid.isEmpty())
            ssid = val;
        else if (key.compare(QStringLiteral("Name"), Qt::CaseInsensitive) == 0
                 || key == QString::fromUtf8("名称"))
            iface = val;
    }
    const bool wasAssociated = !ssid.isEmpty();
    if (!wasAssociated) {
        // 已掉线时 netsh 不再显示 SSID，但固定热点的 Profile 仍可用于主动重连。
        ssid = QStringLiteral("TS_F1_8825");
        qCWarning(lcBus) << "当前 Wi-Fi 已断开，改用已保存热点重新连接" << ssid;
    }
    if (iface.isEmpty()) {
        qCWarning(lcBus) << "重置 Wi-Fi 失败: 未解析到无线接口名，netsh 输出:"
                         << out.left(500).simplified();
        return false;
    }

    qCWarning(lcBus) << "重置 Wi-Fi 链路:" << iface << ssid;
    if (wasAssociated) {
        QProcess d;
        d.start("netsh", QStringList() << "wlan" << "disconnect"
                                       << QStringLiteral("interface=%1").arg(iface));
        d.waitForFinished(3000);
    }

    QProcess c;
    c.start("netsh", QStringList() << "wlan" << "connect"
                                   << QStringLiteral("name=%1").arg(ssid)
                                   << QStringLiteral("ssid=%1").arg(ssid)
                                   << QStringLiteral("interface=%1").arg(iface));
    const bool ok = c.waitForFinished(8000) && c.exitCode() == 0;
    qCInfo(lcBus) << "重置 Wi-Fi 结果:" << (ok ? "成功" : "失败");
    return ok;
}

// netsh/ping 输出可能是 UTF-8，也可能是本地 ANSI(GBK)，先按 UTF-8 解，出现替换符再退回本地编码
QString decodeProcOutput(const QByteArray &raw)
{
    if (raw.isEmpty())
        return QString();
    const QString utf8 = QString::fromUtf8(raw);
    if (!utf8.contains(QChar(QChar::ReplacementCharacter)))
        return utf8;
    return QString::fromLocal8Bit(raw);
}

// 把多行命令输出压成一行，去掉空行并限制总长度，避免诊断日志过长
QString compactProcOutput(const QByteArray &raw, int maxLen = 1200)
{
    const QString out = decodeProcOutput(raw);
    QStringList lines;
    for (const QString &line : out.split(QLatin1Char('\n'))) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty())
            lines << trimmed;
    }
    return lines.join(QStringLiteral(" | ")).left(maxLen);
}

// 代理/VPN TUN 常用的 198.18.0.0/15 网段
bool isProxyTunAddress(const QHostAddress &addr)
{
    bool ok = false;
    const quint32 v = addr.toIPv4Address(&ok);
    if (!ok)
        return false;
    return (v & 0xFFFE0000u) == 0xC6120000u;
}

// 校验本地地址与网关是否在同一正常局域网；返回空字符串表示通过，否则返回拒绝原因
QString checkLocalNetwork(const QHostAddress &local, const QHostAddress &peer)
{
    if (isProxyTunAddress(local)) {
        return QString::fromUtf8("本机地址 %1 属于代理/VPN TUN 网段(198.18.0.0/15)，连接会被代理接管")
                .arg(local.toString());
    }
    bool lok = false, pok = false;
    const quint32 lv = local.toIPv4Address(&lok);
    const quint32 pv = peer.toIPv4Address(&pok);
    if (lok && pok && ((lv >> 8) != (pv >> 8))) {
        return QString::fromUtf8("本机地址 %1 与网关 %2 不在同一网段，Wi-Fi 可能未连上或流量走了代理/VPN")
                .arg(local.toString()).arg(peer.toString());
    }
    return QString();
}

// 查询 WLAN 接口状态(connected/disconnected/...)，无无线网卡或查询失败返回空
QString wlanInterfacesState()
{
    QProcess p;
    p.start(QStringLiteral("netsh"), QStringList() << "wlan" << "show" << "interfaces");
    if (!p.waitForStarted(1500) || !p.waitForFinished(3000)) {
        p.kill();
        return QString();
    }
    const QString out = decodeProcOutput(p.readAllStandardOutput());
    const QString cnState = QString::fromUtf8("状态");
    for (const QString &line : out.split(QLatin1Char('\n'))) {
        const int colon = line.indexOf(QLatin1Char(':'));
        if (colon < 0)
            continue;
        const QString key = line.left(colon).trimmed();
        const QString val = line.mid(colon + 1).trimmed();
        if (key.compare(QStringLiteral("State"), Qt::CaseInsensitive) == 0 || key == cnState)
            return val;
    }
    return QString();
}

bool isWlanStateDisconnected(const QString &st)
{
    if (st.isEmpty())
        return false;
    return st.compare(QStringLiteral("disconnected"), Qt::CaseInsensitive) == 0
            || st.contains(QString::fromUtf8("断开"));
}
}


// 辅助函数：计算字节序列的校验和（简单求和）
quint8 ScanControlHuiChuan::calculateChecksum(const QByteArray &data) {
    quint8 sum = 0;
    for (int i = 0; i < data.size();  ++i) {
        sum += static_cast<quint8>(data.at(i));
    }
    return sum;
}







void ScanControlHuiChuan::processFrame(const QByteArray& frame)
{
    // ===== 长度校验 =====
    // CMD(5) + DATA(7) = 12 byte
    if (frame.size() < 12) {
        qCDebug(lcBus) << "[0x90] 帧长错误:" << frame.size();
        return;
    }

    const uint8_t* buf = reinterpret_cast<const uint8_t*>(frame.constData());

    // ===== 帧头校验 =====
    if (buf[0] != 0x3E || buf[1] != 0x90) {
        qCDebug(lcBus) << "[0x90] 帧头错误:" << frame.toHex(' ').toUpper();
        return;
    }

    uint8_t id      = buf[2];
    uint8_t len     = buf[3];   // 应为 0x06
    uint8_t cmd_sum = buf[4];

    // ===== CMD 校验 =====
    uint8_t calc_cmd_sum = buf[0] + buf[1] + buf[2] + buf[3];
    if (cmd_sum != calc_cmd_sum) {
        qCDebug(lcBus) << "[0x90] 命令校验错误:" << frame.toHex(' ').toUpper();
        return;
    }

    int dataIndex = 5;

    // ===== DATA 校验 =====
    uint8_t data_sum = buf[dataIndex + 6];  // DATA_SUM
    uint8_t calc_data_sum = 0;
    for (int i = 0; i < 6; ++i) {
        calc_data_sum += buf[dataIndex + i];
    }

    if (data_sum != calc_data_sum) {
        qCDebug(lcBus) << "[0x90] 数据校验错误:" << frame.toHex(' ').toUpper();
        return;
    }

    // ===== 数据解析 =====
    uint16_t encoder =
            (uint16_t)(buf[dataIndex + 1] << 8 | buf[dataIndex + 0]);

    uint16_t encoderRaw =
            (uint16_t)(buf[dataIndex + 3] << 8 | buf[dataIndex + 2]);

    uint16_t encoderOffset =
            (uint16_t)(buf[dataIndex + 5] << 8 | buf[dataIndex + 4]);

    // ===== 输出 =====
    qCDebug(lcPos) << "[0x90] ID:" << id
             << "Encoder:" << encoder
             << "Raw:" << encoderRaw
             << "Offset:" << encoderOffset;

    // ===== 信号输出 =====
    //emit positionChange(encoder);          // 实际位置
    //emit encoderRawChange(encoderRaw);     // 原始编码器
    //emit encoderOffsetChange(encoderOffset); // 零偏
}


void ScanControlHuiChuan::processFrame92(const QByteArray& frame)
{
    qCDebug(lcBus) << "[0x92] 收到帧, size:" << frame.size()
             << "hex:" << frame.toHex(' ');

    // ===== 长度校验 =====
    // CMD(5) + DATA(9) = 14 byte
    if (frame.size() < 14) {
        qCDebug(lcBus) << "[0x92] 帧长错误:" << frame.size();
        return;
    }


    const uint8_t* buf = reinterpret_cast<const uint8_t*>(frame.constData());

    // ===== 帧头 + 命令校验 =====
    if (buf[0] != 0x3E || buf[1] != 0x92) {
        qCDebug(lcBus) << "[0x92] 帧头错误";
        return;
    }

    uint8_t id      = buf[2];
    uint8_t len     = buf[3];   // 必须是 0x08
    uint8_t cmd_sum = buf[4];

    if (len != 0x08) {
        qCDebug(lcBus) << "[0x92] 数据长度错误: 期望 0x08, 实际:" << len;
        return;
    }


    // ===== CMD 校验 =====
    uint8_t calc_cmd_sum = buf[0] + buf[1] + buf[2] + buf[3];
    if (cmd_sum != calc_cmd_sum) {
        qCDebug(lcBus) << "[0x92] 命令校验错误";
        return;
    }

    int dataIndex = 5;

    // ===== DATA 校验 =====
    uint8_t data_sum = buf[dataIndex + 8];  // DATA_SUM
    uint8_t calc_data_sum = 0;
    for (int i = 0; i < 8; ++i) {
        calc_data_sum += buf[dataIndex + i];
    }

    if (data_sum != calc_data_sum) {
        qCDebug(lcBus) << "[0x92] 数据校验错误";
        return;
    }

    // ===== 解析 motorAngle (int64_t, little-endian) =====
    int64_t motorAngle = 0;
    for (int i = 0; i < 8; ++i) {
        motorAngle |= (int64_t(buf[dataIndex + i]) << (8 * i));
    }

    // 单位换算：0.01° / LSB
    double angleDeg = motorAngle * 0.01;

    // ===== 输出 =====
    qCDebug(lcPos) << "[0x92] 解析成功 ID:" << id
             << "motorAngle(raw):" << motorAngle
             << "angle(deg):" << angleDeg
             << "mm:" << angleDeg / 60.0;

    // ===== 信号 =====
    if(id==2){
        emit positionChangex(angleDeg/60.0);     // 实际工程角度（°）
    }else {
        emit positionChangey(angleDeg/60.0);
    }



}


// ------ 位置回包派发 + 跳变过滤 ------
// axisId: 1 = Y, 2 = X (协议固定)
// mm:     已换算成 mm 的角度值
// strictAxis = true ：来自带轴号的完整帧(13/14 字节)，自证身份，可信；
//                     此时只做超量程和"突变到不合理大值"过滤，0 是合法值不丢。
// strictAxis = false：来自 9 字节滑窗兜底，仅按 lastQueriedAxisId 路由，
//                     再叠加"0 噪声"过滤（持有非零位置时突然蹦 0 多半是 ACK 误锚定）。
void ScanControlHuiChuan::dispatchAxisMm(uint8_t axisId, double mm, bool strictAxis)
{
    AxisStats& stat = axisStat(axisId);
    const char* axisName = (axisId == 2) ? "X" : "Y";

    // 只有回包轴号与本次查询的轴一致，才算本次查询结束；
    // 迟到的上一轴回包不能提前释放总线，否则会和真正的回包撞帧。
    if (waitingPosReply && axisId == lastQueriedAxisId) {
        waitingPosReply = false;
        missedPosReplyCount = 0;
        busIdle.start();
        stat.replies++;
        if (stat.timeoutStreak >= 3) {
            qCInfo(lcBus) << axisName << "轴位置回包恢复，此前连续超时" << stat.timeoutStreak << "次";
        }
        stat.timeoutStreak = 0;
    } else {
        stat.late++;
        qCDebug(lcBus) << axisName << "轴迟到/多余回包, 当前查询轴 =" << lastQueriedAxisId;
    }

    // 合理性上限：只拦明显离谱的解析错位，不是行程限制。
    // 旧值 1000mm 会把行程/目标超过 1000mm 的正常回包全部丢掉，导致永远到不了位。
    if (qAbs(mm) > kMaxPlausibleMm) {
        stat.rejects++;
        qCWarning(lcPos) << axisName << "轴位置超出合理范围被丢弃:" << mm << "mm";
        return;
    }

    // 0x80 之后驱动器多圈计数被清，读数整体平移：用这一帧重建 offset，
    // 界面从断使能前的位置接着走，不再跳到接近 0。
    // 0x80 刚写出时可能还有一帧旧坐标的回包在路上，要等过了保护时间再对齐。
    const bool anchorPending = (axisId == 2) ? anchorPendingX : anchorPendingY;
    const bool anchorDue = anchorPending
            && (!sinceMotorOff.isValid() || sinceMotorOff.elapsed() >= kAnchorGuardMs);
    if (anchorDue)
        anchorPositionReference(axisId, mm);

    if ((axisId == 2) ? anchorPendingX : anchorPendingY) {
        // 还没拿到 0x80 之后的有效读数：界面保持最后坐标，别拿另一套坐标系的数刷新
        stat.sinceUpdate.restart();
        qCDebug(lcPos) << axisName << "轴等待坐标对齐，忽略本帧" << mm << "mm";
        return;
    }

    // 之后的过滤、显示、对外信号统一用软件坐标（驱动器读数 + offset）
    const double offsetMm = (axisId == 2) ? posOffsetX : posOffsetY;
    double mmSw = mm + offsetMm;

    double& lastMm   = (axisId == 2) ? lastXmm : lastYmm;
    bool&   hasLast  = (axisId == 2) ? hasLastX : hasLastY;
    int&    rejCount = (axisId == 2) ? rejectCountX : rejectCountY;

    bool&   startupCheck = (axisId == 2) ? startupBaselineCheckX : startupBaselineCheckY;
    bool&   memValidRef  = (axisId == 2) ? absMemValidX : absMemValidY;
    double& memRef       = (axisId == 2) ? absMemX : absMemY;
    double& savedSwRef   = (axisId == 2) ? savedSwX : savedSwY;
    bool&   pendingRef   = (axisId == 2) ? anchorPendingX : anchorPendingY;
    double& offsetRef    = (axisId == 2) ? posOffsetX : posOffsetY;

    // 启动/重连后的首帧与上次可信坐标比对：驱动器若在程序外断电重启，
    // 多圈计数清零会让“读数+旧offset”明显偏离记忆坐标(>2mm)。
    // 仅当上次落盘时该轴确认静止才按记忆坐标重新锚定；上次仍在运动(被强杀)时
    // 位置可能确实在变化，只告警不改写坐标，提示操作员核对后重新设置零点。
    if (!hasLast && startupCheck) {
        startupCheck = false;
        const bool wasIdle = (axisId == 2) ? savedIdleX : savedIdleY;
        if (memValidRef && qAbs(mmSw - memRef) > kBaselineJumpAlarmMm) {
            if (wasIdle) {
                qCCritical(lcPos) << axisName << "轴启动位置与记忆坐标不符:" << mmSw << "mm vs 记忆"
                                  << memRef << "mm (差" << (mmSw - memRef)
                                  << "mm, 驱动器读数" << mm << ")，疑似驱动器断电重启/多圈计数清零；"
                                  << "已按上次静止时的记忆坐标" << memRef << "mm 重新对齐，"
                                  << "请核对机械位置并重新设置零点";
                savedSwRef = memRef;
                pendingRef = true;
                sinceMotorOff.restart();
                anchorPositionReference(axisId, mm);
                mmSw = mm + offsetRef;
            } else {
                qCCritical(lcPos) << axisName << "轴启动位置与记忆坐标不符:" << mmSw << "mm vs 记忆"
                                  << memRef << "mm (差" << (mmSw - memRef)
                                  << "mm, 驱动器读数" << mm << ")，上次退出时轴可能在运动中，"
                                  << "也可能是驱动器断电重启/多圈计数清零或停机期间被移动；"
                                  << "未自动改写坐标，请核对实际位置并重新设置零点";
            }
        }
    }

    // 运行中驱动器独立掉电/重启检测：
    // 电机使能、没有位置目标且空闲(无运动指令、无位置变化)时，位置不可能自己突变 >2mm，
    // 一旦出现就是多圈计数丢失或受到外力；按突变前的可信软件坐标重新锚定，
    // 保证后续 0xA4 相对位移仍然正确，同时提示重新设置零点。
    // 但必须排除“刚发停止/断使能/设零后的减速滑行”：
    //   1) 停止后第一帧只做坐标重新同步，不参与突变判定；
    //   2) 停止后 kIdleJumpGuardMs 内不判定(期间可能仍在滑行)；
    //   3) 等停稳/设零等流程期间不判定。
    bool skipIdleJump = false;
    if (!axisStopSettled[axisId]) {
        axisStopSettled[axisId] = true;
        skipIdleJump = true;
    }
    const bool axisEnabled = (axisId == 2) ? !motorOffX : !motorOffY;
    const bool stopCooldown = sinceAxisStop[axisId].isValid()
            && sinceAxisStop[axisId].elapsed() < kIdleJumpGuardMs;
    const bool axisIdle = !skipIdleJump
            && !stopSettleActive && !zeroWaitActive
            && !stopCooldown
            && !axisHasTarget[axisId]
            && (!sinceAxisCmd[axisId].isValid() || sinceAxisCmd[axisId].elapsed() > kIdleJumpGuardMs)
            && (!sinceAxisMove[axisId].isValid() || sinceAxisMove[axisId].elapsed() > kIdleJumpGuardMs);
    if (hasLast && axisEnabled && axisIdle && qAbs(mmSw - lastMm) > kBaselineJumpAlarmMm) {
        qCCritical(lcPos) << axisName << "轴在无运动指令时位置突变:" << lastMm << "->" << mmSw
                          << "mm (驱动器读数" << mm << ")，疑似驱动器掉电重启/多圈计数丢失或受外力推动；"
                          << "已按突变前坐标" << lastMm << "mm 重新对齐，请核对机械位置并重新设置零点";
        savedSwRef = lastMm;
        memRef = lastMm;
        memValidRef = true;
        pendingRef = true;
        sinceMotorOff.restart();
        anchorPositionReference(axisId, mm);
        mmSw = mm + offsetRef;
    }

    // 跳变过滤：strict 帧放宽到 500mm；滑窗兜底维持 100mm。
    // 连续被拒 kMaxJumpRejects 次视为真实变化，强制接受，避免该轴永久不刷新。
    const double jumpLimit = strictAxis ? 500.0 : 100.0;
    if (hasLast && qAbs(mmSw - lastMm) > jumpLimit) {
        if (++rejCount < kMaxJumpRejects) {
            stat.rejects++;
            qCWarning(lcPos) << axisName << "轴位置跳变被拒:" << mmSw << "上次:" << lastMm
                             << "第" << rejCount << "次" << "strict:" << strictAxis;
            return;
        }
        qCCritical(lcPos) << axisName << "轴连续" << rejCount << "次位置大幅跳变，按真实位置接受:"
                          << mmSw << "上次:" << lastMm
                          << "；若电机未执行运动或与目标明显不符，可能是驱动器断电重启/多圈清零，"
                          << "请核对并重新设置零点";
    }
    // "0 噪声"过滤：仅在不可信的滑窗匹配时启用
    if (!strictAxis && hasLast && qAbs(lastMm) > 2.0 && qAbs(mmSw) < 0.001) {
        stat.rejects++;
        qCDebug(lcPos) << axisName << "轴滑窗匹配到疑似假 0，丢弃, 上次:" << lastMm;
        return;
    }

    qCDebug(lcPos) << axisName << "轴位置更新:" << mmSw << "mm"
                   << "(驱动器读数" << mm << ", strict:" << strictAxis
                   << ", 上次:" << (hasLast ? lastMm : 0) << ")";
    // 长行程中只要主动轴位置还在明显变化，就持续刷新“运动中”判定：
    // 按轴分别记录，回原等两轴同时运动时两轴都能保持高频轮询。
    const bool movedEnough = !hasLast || qAbs(mmSw - lastMm) > 0.05;
    if (axisId == 1 || axisId == 2) {
        if (movedEnough)
            sinceAxisMove[axisId].restart();
        // 位置模式目标已到达(0.5mm 内)：结束该轴的高频轮询状态
        if (axisHasTarget[axisId] && qAbs(mmSw - axisTargetSwMm[axisId]) <= 0.5)
            axisHasTarget[axisId] = false;
    }
    rejCount = 0;
    lastMm = mmSw;
    hasLast = true;
    stat.sinceUpdate.restart();
    if (axisId == 2) {
        ++posUpdateSeqX;
        emit positionChangex(mmSw);
    } else {
        ++posUpdateSeqY;
        emit positionChangey(mmSw);
    }
}


// 容错解析：分三层定位 0x92 位置回包
//   L1 完整帧 3E 92 ID 08 SUM <8 angle> <sum>           (14B, 轴号最可信)
//   L2 吃掉头 92 ID 08 SUM <8 angle> <sum>              (13B, 仍可信)
//   L3 吃掉更多 N + 08 IDSUM <8 angle> <sum>            (>=11B 锚点)
//      0xDA = 3E+92+02+08  -> X轴；0xD9 = 3E+92+01+08 -> Y轴
//      只要碎片里出现 "08 DA" 或 "08 D9" + 8字节 + 校验匹配，就能直接拿到轴号。
//   L4 都没命中再用 9字节滑窗 + lastQueriedAxisId 兜底（最不可信）
void ScanControlHuiChuan::parseAngleByChecksum()
{
    // 在指定位置尝试一种已知模式，命中就 dispatch 并返回应消费的字节数；0=未匹配
    // layer 同时回报命中层级，日志里能看出网关是否吃帧头/粘包。
    auto tryAt = [this](int idx, int &layer) -> int {
        layer = 0;
        const int n = rxBuffer.size();
        const uint8_t* base = reinterpret_cast<const uint8_t*>(rxBuffer.constData());

        // L1: 14 字节完整帧
        if (idx + 14 <= n) {
            const uint8_t* q = base + idx;
            if (q[0]==0x3E && q[1]==0x92 && (q[2]==0x01||q[2]==0x02) && q[3]==0x08
                && uint8_t(q[0]+q[1]+q[2]+q[3]) == q[4]) {
                uint8_t s=0; for (int k=0;k<8;++k) s += q[5+k];
                if (s == q[13]) {
                    int64_t a=0; for (int k=0;k<8;++k) a |= (int64_t(q[5+k])<<(8*k));
                    layer = 1;
                    dispatchAxisMm(q[2], (a*0.01)/60.0, true);
                    return 14;
                }
            }
        }
        // L2: 13 字节，被吃掉 0x3E
        if (idx + 13 <= n) {
            const uint8_t* q = base + idx;
            if (q[0]==0x92 && (q[1]==0x01||q[1]==0x02) && q[2]==0x08) {
                uint8_t s=0; for (int k=0;k<8;++k) s += q[4+k];
                if (s == q[12]) {
                    int64_t a=0; for (int k=0;k<8;++k) a |= (int64_t(q[4+k])<<(8*k));
                    layer = 2;
                    dispatchAxisMm(q[1], (a*0.01)/60.0, true);
                    return 13;
                }
            }
        }
        // L3: 以 "08 DA/D9" 做锚点，吃掉 1~多 字节都能救回来
        //     模式: <08> <IDSUM> <8 angle> <sum>  共 11 字节
        if (idx + 11 <= n) {
            const uint8_t* q = base + idx;
            if (q[0]==0x08 && (q[1]==0xDA || q[1]==0xD9)) {
                uint8_t s=0; for (int k=0;k<8;++k) s += q[2+k];
                if (s == q[10]) {
                    uint8_t axisId = (q[1]==0xDA) ? 2 : 1;
                    int64_t a=0; for (int k=0;k<8;++k) a |= (int64_t(q[2+k])<<(8*k));
                    layer = 3;
                    dispatchAxisMm(axisId, (a*0.01)/60.0, true);
                    return 11;
                }
            }
        }
        return 0;
    };

    // 第一轮：从头扫，命中任一层就消费，从头再来
    int i = 0;
    while (i + 11 <= rxBuffer.size()) {
        int layer = 0;
        int consumed = tryAt(i, layer);
        if (consumed > 0) {
            // 按命中层级计数：透明网关下 L1 应占 100%，L2/L3 一旦出现就是字节流被改写
            if (layer == 1) {
                ++statParseL1;
                ++cumParseL1;
            } else if (layer == 2) {
                ++statParseL2;
                ++cumParseL2;
            } else if (layer == 3) {
                ++statParseL3;
                ++cumParseL3;
                if (i > statL3OffsetMax)
                    statL3OffsetMax = i;
            }
            // 正常帧不再逐帧打印"命中 Lx/偏移"和"跳过非位置字节"，
            // 统计看每 10 秒汇总，原始样本只在异常/停扫诊断时输出。
            if (i > 0)
                statJunkBytes += i;
            rxBuffer.remove(0, i + consumed);
            i = 0;
            continue;
        }
        ++i;
    }

    // 第二轮（已禁用）：9 字节滑窗兜底太容易把另一轴的位置错认成本轴，
    // 触发 jump reject 后该轴位置就不再刷新，到位检测会卡到 15s 超时。
    // L1/L2/L3 三层带轴号锚定已经足够覆盖网关吃头/粘包的情况，
    // 这里如果再走滑窗，弊远大于利 —— 直接关掉。


    // 防止缓冲无限增长：保留尾部最多 32 字节(可能是半截帧)
    if (rxBuffer.size() > 256) {
        statJunkBytes += rxBuffer.size() - 32;
        qCWarning(lcBus) << "接收缓冲溢出，丢弃" << rxBuffer.size() - 32 << "字节未识别数据";
        rxBuffer.remove(0, rxBuffer.size() - 32);
    }
}




ScanControlHuiChuan::ScanControlHuiChuan(QObject *parent) :
    ScanControlAbstract(parent)
{
    init();
}


ScanControlHuiChuan::~ScanControlHuiChuan()
{
    qCInfo(lcBus) << "汇川控制器析构, 未发出指令" << txQueue.size() << "条"
                  << "socket 状态" << (tcpSocket ? lockeLog::socketStateName(tcpSocket->state())
                                                : QString::fromUtf8("无"));
    // 退出时先标记为主动断开，避免触发“意外断开”误报
    userDisconnect = true;
    // 先停掉调度和重连，防止关闭过程中又发查询、又发起连接
    if (timer) timer->stop();
    if (reconnectTimer) reconnectTimer->stop();
    if (connectTimeoutTimer) connectTimeoutTimer->stop();
    if (connVerifyTimer) connVerifyTimer->stop();
    if (positionSaveTimer) positionSaveTimer->stop();
    if (zeroWaitTimer) zeroWaitTimer->stop();
    zeroWaitActive = false;

    // 程序退出前断使能，避免电机一直锁住、现场无法手推。
    // releaseMotorsDirect 内部会等数据真正写进内核，不能写完立刻 abort。
    releaseMotorsDirect("程序退出", true);

    if (tcpSocket) {
        // 优雅关闭：先发 FIN 并等网关确认。直接 abort 会丢弃发送缓冲，
        // 把刚写的 0x80 一起冲掉，电机就会保持使能。
        if (tcpSocket->state() == QAbstractSocket::ConnectedState) {
            tcpSocket->disconnectFromHost();
            if (tcpSocket->state() != QAbstractSocket::UnconnectedState
                && !tcpSocket->waitForDisconnected(500)) {
                qCWarning(lcBus) << "等待网关断开超时(500ms)，强制 abort:"
                                 << tcpSocket->errorString();
                tcpSocket->abort();
            }
        } else if (tcpSocket->state() != QAbstractSocket::UnconnectedState) {
            tcpSocket->abort();
        }
    }
    delete tcpSocket;
    tcpSocket = nullptr;
    if (settings) {

        delete settings;
        settings = nullptr;
    }

    if (reconnectTimer) {
        reconnectTimer->stop();
        delete reconnectTimer;
        reconnectTimer = nullptr;
    }
    if (connVerifyTimer) {
        connVerifyTimer->stop();
        delete connVerifyTimer;
        connVerifyTimer = nullptr;
    }
    if (timer) {
        timer->stop();
        delete timer;
        timer = nullptr;
    }
}




void ScanControlHuiChuan::on_connectBtn_clicked()
{
    // 操作员手动操作优先：停掉自动重连，避免和手动连接抢同一个 socket
    if (reconnectTimer)
        reconnectTimer->stop();
    if (connectTimeoutTimer)
        connectTimeoutTimer->stop();
    if (connVerifyTimer)
        connVerifyTimer->stop();
    reconnectAttempts = 0;
    lastWifiResetAttempt = -1;

    // 只连接一次 socket 信号，防止每次点击"连接"都重复 connect 导致回调多次触发
    if (!isSocketSignalConnected) {
        isSocketSignalConnected = true;

        // 连接成功
        connect(tcpSocket, &QTcpSocket::connected, this, [this]{
            connectedSince.restart();
            // 关掉 Nagle：位置查询帧只有 5 字节，Nagle 可能压住等 ACK(最长约 40ms)，
            // 再叠加网关打包时间就会逼近 300ms 回包超时。每次(重)连接 socket 都是新的，必须重设。
            // Qt5 的 setSocketOption 返回 void，用 socketOption 回读确认是否真的生效。
            tcpSocket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
            if (tcpSocket->socketOption(QAbstractSocket::LowDelayOption).toInt() != 0) {
                qCInfo(lcBus) << "已启用 TCP_NODELAY(低延迟发送)";
            } else {
                qCWarning(lcBus) << "TCP_NODELAY 未生效，位置查询可能被 Nagle 延迟";
            }
            if (reconnectTimer)
                reconnectTimer->stop();
            if (connectTimeoutTimer)
                connectTimeoutTimer->stop();
            if (connVerifyTimer)
                connVerifyTimer->stop();
            // 本地地址/网段校验：若本机是代理/VPN TUN(198.18.0.0/15) 或与网关不同网段，
            // TCP 可能只是“假连接”，直接判失败并断开(随后计入自动重连失败次数)
            const QString rejectReason = checkLocalNetwork(tcpSocket->localAddress(),
                                                           tcpSocket->peerAddress());
            if (!rejectReason.isEmpty()) {
                connectionRejected = true;
                connValidated = false;
                qCCritical(lcBus) << "连接校验失败:" << rejectReason
                                  << "网关" << PlcIP << PlcPort
                                  << "本地" << tcpSocket->localAddress().toString() << tcpSocket->localPort()
                                  << "对端" << tcpSocket->peerAddress().toString() << tcpSocket->peerPort()
                                  << "WLAN状态" << wlanInterfacesState()
                                  << "请关闭代理/VPN TUN 或先连上网关所在 Wi-Fi";
                tcpSocket->abort();
                return;
            }
            const int attempts = reconnectAttempts;
            connValidated = false;
            qCInfo(lcBus) << "网关 TCP 已建立" << PlcIP << PlcPort
                          << "本地" << tcpSocket->localAddress().toString() << tcpSocket->localPort()
                          << "对端" << tcpSocket->peerAddress().toString() << tcpSocket->peerPort()
                          << (attempts > 0 ? QString("(自动重连第%1次，等待数据验证)").arg(attempts)
                                           : QString::fromUtf8("(等待数据验证)"));
            userDisconnect = false;
            resetBusState();
            emit tcpStateChange(true);
            if (connVerifyTimer)
                connVerifyTimer->start();
        });

        // 断开连接：把连接保持时长、错误、在途查询、最后位置时间一次性记全
        connect(tcpSocket, &QTcpSocket::disconnected, this, [this]{
            if (connectTimeoutTimer)
                connectTimeoutTimer->stop();
            if (connVerifyTimer)
                connVerifyTimer->stop();
            const bool wasUserDisconnect = userDisconnect;
            const bool wasRejected = connectionRejected;
            connectionRejected = false;
            connValidated = false;
            const qint64 heldMs = connectedSince.isValid() ? connectedSince.elapsed() : -1;
            const qint64 xAge = statX.sinceUpdate.isValid() ? statX.sinceUpdate.elapsed() : -1;
            const qint64 yAge = statY.sinceUpdate.isValid() ? statY.sinceUpdate.elapsed() : -1;
            if (wasUserDisconnect) {
                qCInfo(lcBus) << "网关已断开(操作员主动断开)" << PlcIP << PlcPort
                              << "连接保持" << heldMs << "ms";
            } else if (wasRejected) {
                qCWarning(lcBus) << "无效连接已断开(本地地址异常或重连后无数据，不计为正常连接)"
                                 << PlcIP << PlcPort << "连接保持" << heldMs << "ms"
                                 << "WLAN状态" << wlanInterfacesState();
            } else {
                qCCritical(lcBus) << "网关连接意外断开" << PlcIP << PlcPort
                                  << "连接保持" << heldMs << "ms"
                                  << "错误" << lockeLog::socketErrorName(tcpSocket->error())
                                  << tcpSocket->errorString()
                                  << "未发出指令" << txQueue.size() << "条被丢弃"
                                  << "在途位置查询" << (waitingPosReply ? (lastQueriedAxisId == 2 ? "X" : "Y") : "无")
                                  << "等待" << posReplyWait.elapsed() << "ms"
                                  << "最后位置 X" << xAge << "ms前/Y" << yAge << "ms前"
                                  << "WLAN状态" << wlanInterfacesState()
                                  << "电机仍保持使能(0x80 已无法送达)，需手推请重连后按结束或重启网关";
            }
            userDisconnect = false;
            resetBusState();
            emit tcpStateChange(false);
            if (!wasUserDisconnect)
                scheduleReconnect(wasRejected ? "连接验证失败" : "意外断开");
        });

        // socket 状态每次变化都记一笔，断连前后能还原完整过程
        connect(tcpSocket, &QTcpSocket::stateChanged, this,
                [](QAbstractSocket::SocketState state){
            qCInfo(lcBus) << "网关 socket 状态 ->" << lockeLog::socketStateName(state)
                          << "(" << static_cast<int>(state) << ")";
        });

        // ❗连接失败 / 网络错误（关键）
        connect(tcpSocket,
                QOverload<QAbstractSocket::SocketError>::of(&QTcpSocket::error),
                this,
                [this](QAbstractSocket::SocketError err){
            // 错误信号可能在 waitForBytesWritten() 内被同步再次触发：
            // 若在错误处理里再调用 releaseMotorsDirect，就会递归到栈溢出，
            // 表现为关闭程序时日志刷屏几千行后进程直接消失。
            if (handlingSocketError) {
                qCDebug(lcBus) << "socket 错误处理中，忽略嵌套错误" << static_cast<int>(err);
                return;
            }
            handlingSocketError = true;
            qCWarning(lcBus) << "网关 socket 错误: 代码" << static_cast<int>(err)
                             << lockeLog::socketErrorName(err) << tcpSocket->errorString()
                             << "状态" << lockeLog::socketStateName(tcpSocket->state())
                             << "操作员主动断开:" << userDisconnect;
            if (connectTimeoutTimer)
                connectTimeoutTimer->stop();

            // RemoteHostClosedError 表示对端已经关闭，再写 0x80 只会触发无效 socket 告警。
            // 其它仍保持连接的故障，尽最大努力把断使能发出去。
            if (!userDisconnect
                && err != QAbstractSocket::RemoteHostClosedError
                && tcpSocket->state() == QAbstractSocket::ConnectedState) {
                releaseMotorsDirect("socket 错误");
            }

            // 已建立连接的清理由 disconnected 统一完成，避免提前清掉断链诊断并重复通知 UI。
            if (tcpSocket->state() == QAbstractSocket::UnconnectedState) {
                resetBusState();
                emit tcpStateChange(false);
            }
            if (!userDisconnect)
                scheduleReconnect("socket 错误");
            handlingSocketError = false;
        });

        // 收到数据（只连接一次）
        // 不再因为 "现在没在等位置回包" 就 clear() 缓冲：
        // 实测 0x92 回包延迟有时 80~150ms，等到回包到达时 waitingPosReply 可能已经被
        // 上层超时复位，再 clear 就把回包丢了。这里只解析有协议自证身份的位置帧
        // (parseAngleByChecksum 内部按 92 ID 08 / 08 DA(D9) 锚点)，其它字节做溢出保护。
        connect(tcpSocket, &QTcpSocket::readyRead, this, [this]() {
            const QByteArray chunk = tcpSocket->readAll();
            sinceLastRxBytes.restart();
            lastRxSample = chunk.left(32);
            // 连接有效性确认：TCP 建立后收到网关任何数据(哪怕坏帧)即认为链路通了
            if (!connValidated && !chunk.isEmpty()) {
                connValidated = true;
                if (connVerifyTimer)
                    connVerifyTimer->stop();
                reconnectAttempts = 0;
                lastWifiResetAttempt = -1;
                qCInfo(lcBus) << "连接验证通过: 已收到网关数据" << chunk.size()
                              << "字节，重连计数清零";
            }
            const bool wasWaitingReply = waitingPosReply;
            // 记录本次查询的首包延迟(网络波动指标)：查询发出 → 第一次收到任何字节
            if (waitingPosReply && !replyRxCaptured) {
                replyRxCaptured = true;
                recentReplyLatencies.append(posReplyWait.elapsed());
                while (recentReplyLatencies.size() > 16)
                    recentReplyLatencies.removeFirst();
            }
            const qint64 parsedBefore = cumParseL1 + cumParseL2 + cumParseL3;
            rxBuffer.append(chunk);
            parseAngleByChecksum();
            const qint64 parsedAfter = cumParseL1 + cumParseL2 + cumParseL3;
            // 正常解析成功的回包不再逐帧打原始 hex/命中/跳过日志；
            // 正在等位置回包却一个位置帧都解析不出时，只记录坏帧样本，
            // 原始样本统一由随后的"查询超时/提前释放"日志输出一条，避免同一坏帧打两行。
            if (wasWaitingReply && parsedAfter == parsedBefore && chunk.size() >= 8) {
                recentRxSamples.append(chunk.left(24));
                while (recentRxSamples.size() > 3)
                    recentRxSamples.removeFirst();
            }
            // 解析完后还很大说明全是非位置帧的 ACK，丢掉防膨胀
            if (rxBuffer.size() > 256) {
                qCWarning(lcBus) << "接收缓冲仍有" << rxBuffer.size()
                                 << "字节未识别数据，截尾保留32字节";
                rxBuffer.remove(0, rxBuffer.size() - 32);
            }
        });


    }



    const QAbstractSocket::SocketState st = tcpSocket->state();
    qCInfo(lcBus) << "连接按钮: 当前状态" << lockeLog::socketStateName(st)
                  << "目标" << PlcIP << PlcPort;

    // 状态切换
    if (st == QAbstractSocket::ConnectedState) {
        if (userDisconnect) {
            qCInfo(lcBus) << "断开已在进行中，忽略重复点击";
            return;
        }
        userDisconnect = true;
        if (connVerifyTimer)
            connVerifyTimer->stop();
        qCInfo(lcBus) << "操作员主动断开网关" << PlcIP << PlcPort
                      << "连接保持" << (connectedSince.isValid() ? connectedSince.elapsed() : -1) << "ms";
        // 先让 0x80 断使能发出去（2 帧，留 400ms），再真正断开；
        // 否则一断开队列就被清空，电机保持使能，手推不动。
        // 清掉待发指令，避免 0x80 排在一堆运动指令后面来不及发出。
        if (!txQueue.isEmpty()) {
            qCInfo(lcBus) << "断开前丢弃" << txQueue.size() << "条未发出的指令";
            txQueue.clear();
        }
        releaseMotors();
        QTimer::singleShot(400, this, [this]{
            if (tcpSocket && tcpSocket->state() == QAbstractSocket::ConnectedState) {
                qCInfo(lcBus) << "断使能等待结束，执行断开";
                tcpSocket->disconnectFromHost();
            }
        });
    } else {
        if (st == QAbstractSocket::HostLookupState
            || st == QAbstractSocket::ConnectingState
            || st == QAbstractSocket::ClosingState) {
            qCInfo(lcBus) << "取消尚未完成的 socket 操作后重新连接";
            tcpSocket->abort();
        }

        userDisconnect = false;
        connectionRejected = false;
        connValidated = false;
        QElapsedTimer connectElapsed;
        connectElapsed.start();
        qCInfo(lcBus) << "发起网关 TCP 连接" << PlcIP << PlcPort;
        tcpSocket->setProxy(QNetworkProxy::NoProxy);
        tcpSocket->connectToHost(PlcIP, PlcPort);

        if (tcpSocket->waitForConnected(3000)) { // 等待最多3秒
            if (tcpSocket->state() == QAbstractSocket::ConnectedState)
                qCInfo(lcBus) << "网关连接建立耗时" << connectElapsed.elapsed() << "ms";
            else
                qCWarning(lcBus) << "TCP 连接建立但被本地地址/网络校验主动断开，已转入自动重连";
        } else {
            qCCritical(lcBus) << "网关连接失败(3s 超时)" << PlcIP << PlcPort
                              << "错误代码" << static_cast<int>(tcpSocket->error())
                              << lockeLog::socketErrorName(tcpSocket->error())
                              << tcpSocket->errorString()
                              << "状态" << lockeLog::socketStateName(tcpSocket->state())
                              << "请检查 IP/端口、网线和网关电源";
            if (tcpSocket->state() != QAbstractSocket::UnconnectedState)
                tcpSocket->abort();
            emit tcpStateChange(false);
            scheduleReconnect("手动连接失败");
        }
    }

}


void ScanControlHuiChuan::cancelZeroWait(const char* reason)
{
    if (!zeroWaitActive)
        return;
    zeroWaitActive = false;
    if (zeroWaitTimer)
        zeroWaitTimer->stop();
    qCInfo(lcBus) << "设置零点等待已取消(" << reason << ")";
}

void ScanControlHuiChuan::on_setOriginBtn_clicked()
{
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcBus) << "设置零点失败: 网关未连接";
        return;
    }
    if (zeroWaitActive) {
        qCInfo(lcBus) << "设置零点: 正在等待电机停稳，忽略重复点击";
        return;
    }
    // 取消“结束扫查”后尚未到期的延迟 0x80 断使能：
    // 否则它可能在 0x19/0x76 设零序列之后才写出，清掉多圈计数/把电机断使能
    ++motionCommandSeq;

    // 先确认电机停稳：点结束后电机可能仍在减速滑行，立即发 0x19 会把滑行位置写成零点。
    // 等待期间保持位置轮询，位置连续无变化且回包新鲜后才真正执行设零序列。
    zeroWaitActive = true;
    zeroWaitElapsed.start();
    zeroStableSince.start();
    zeroRefX = lastXmm;
    zeroRefY = lastYmm;
    zeroClickSeqX = posUpdateSeqX;
    zeroClickSeqY = posUpdateSeqY;
    qCInfo(lcBus) << "设置零点: 等待电机停稳确认 当前位置 X =" << lastXmm << "Y =" << lastYmm
                  << "(电机坐标 mm) X反馈"
                  << (statX.sinceUpdate.isValid() ? statX.sinceUpdate.elapsed() : -1)
                  << "ms Y反馈"
                  << (statY.sinceUpdate.isValid() ? statY.sinceUpdate.elapsed() : -1) << "ms";
    if (zeroWaitTimer)
        zeroWaitTimer->start();
}

// 确认电机已经停稳后再执行真正的设零序列(0x19 写入零点 + 0x76 重启生效)
void ScanControlHuiChuan::executeZeroSequence()
{
    qCInfo(lcBus) << "开始设零序列: 设零前位置 X =" << lastXmm << "Y =" << lastYmm << "(电机坐标 mm)";

    // 设零期间暂停位置轮询，避免 0x19/0x76 序列被 0x92 查询打断。
    // 不强行清 waitingPosReply：在途的位置回包仍要等它回来，命令排队在其后发出。
    pushsend = true;
    queryXNext = true;

    // ===== 0x19：保存当前位置为零点（写ROM）=====
    // 注意：MWD/MyActuator 协议中 0x19 把当前位置作为零点写入ROM，
    // 实际生效需要电机重启（0x76）。下方在两个轴 0x19 发送完后再各发一条 0x76。

    auto buildAndSend = [this](quint8 cmd, quint8 motorId){
        QByteArray frame;
        frame.append(static_cast<char>(0x3E));   // 帧头
        frame.append(static_cast<char>(cmd));    // 命令
        frame.append(static_cast<char>(motorId));// 电机ID
        frame.append(static_cast<char>(0x00));   // 数据长度
        frame.append(static_cast<char>(calculateChecksum(frame)));
        enqueueFrame(frame);
    };

    // 先把缓存清掉，避免设零后位置显示因缓存延迟感觉"没变"
    hasLastX = false; hasLastY = false;
    lastXmm  = 0;     lastYmm  = 0;
    // 设零就是重建坐标系：偏移归零，不需要再对齐
    posOffsetX = 0; posOffsetY = 0;
    savedSwX = 0;   savedSwY = 0;
    anchorPendingX = false; anchorPendingY = false;
    startupBaselineCheckX = false;
    startupBaselineCheckY = false;
    clearPendingMotions("设置零点");
    absMemX = 0;    absMemY = 0;
    absMemValidX = true; absMemValidY = true;
    savePositionMemory();
    // UI 立即归零，给操作员一个明确反馈
    emit positionChangex(0);
    emit positionChangey(0);

    // 电机关闭状态下 0x19/0x76 不会执行，先恢复两轴运行
    ensureMotorRunning(0x01);
    ensureMotorRunning(0x02);

    // 四条命令依次入队，由调度器按 kBusGapMs 间隔串行发出，不会粘帧
    buildAndSend(0x19, 0x01);
    buildAndSend(0x19, 0x02);
    // 0x76 重启 -> 让 0x19 写入的零点立即生效
    buildAndSend(0x76, 0x01);
    buildAndSend(0x76, 0x02);
    // 协议：电机重启后回到上电默认的“开启”状态
    motorOffX = false;
    motorOffY = false;

    // 给电机重启留时间后再恢复轮询；重启后位置可能大幅变化，放开跳变过滤
    QTimer::singleShot(400, this, [this]() {
        hasLastX = false;
        hasLastY = false;
        pushsend = false;
        qCInfo(lcBus) << "设零序列结束，恢复位置轮询";
    });
}



void ScanControlHuiChuan::on_xAddBtn_pressed()
{
    if (!jogAllowed("X+ 按下")) return;
    updateCurPos = false;
    axisJog = AxisJog::XJogAddPressed;

}

void ScanControlHuiChuan::on_xAddBtn_released()
{
    if (!jogAllowed("X+ 松开")) return;
    updateCurPos = false;
    axisJog = AxisJog::XJogAddReleased;

}

void ScanControlHuiChuan::on_xSubBtn_pressed()
{
    if (!jogAllowed("X- 按下")) return;
    updateCurPos = false;
    axisJog = AxisJog::XJogSubPressed;
}

void ScanControlHuiChuan::on_xSubBtn_released()
{
    if (!jogAllowed("X- 松开")) return;
    updateCurPos = false;
    axisJog = AxisJog::XJogSubReleased;
}

void ScanControlHuiChuan::on_yAddBtn_pressed()
{
    if (!jogAllowed("Y+ 按下")) return;
    updateCurPos = false;
    axisJog = AxisJog::YJogAddPressed;
}

void ScanControlHuiChuan::on_yAddBtn_released()
{
    if (!jogAllowed("Y+ 松开")) return;
    updateCurPos = false;
    axisJog = AxisJog::YJogAddReleased;
}

void ScanControlHuiChuan::on_ySubBtn_pressed()
{
    if (!jogAllowed("Y- 按下")) return;
    updateCurPos = false;
    axisJog = AxisJog::YJogSubPressed;
}

void ScanControlHuiChuan::on_ySubBtn_released()
{
    if (!jogAllowed("Y- 松开")) return;
    updateCurPos = false;
    axisJog = AxisJog::YJogSubReleased;
}

bool ScanControlHuiChuan::jogAllowed(const char* action)
{
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcUi) << "点动" << action << "被忽略: 网关未连接";
        return false;
    }
    if ((tasks.count() != 0) || isEndScan || isAxisStop || isJogDone || isRunTarget) {
        qCWarning(lcUi) << "点动" << action << "被忽略: 控制器忙"
                        << "任务" << tasks.count() << "结束中" << isEndScan << "停止中" << isAxisStop
                        << "点动完成" << isJogDone << "执行目标点" << isRunTarget;
        return false;
    }
    qCInfo(lcUi) << "点动" << action;
    return true;
}





void ScanControlHuiChuan::init()
{
    // 位置记忆随数据根目录走：程序目录可写时仍在程序目录，安装到只读目录时落到用户目录
    settings = new QSettings(lockeLog::dataRoot() + "/scan_setting.ini", QSettings::IniFormat);
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && QT_CONFIG(textcodec)
    // Qt5 的 INI 默认按本地 8 位编码读写，中文区域名会乱码/匹配不上
    settings->setIniCodec("UTF-8");
#endif
    // 上次退出发过 0x80，驱动器多圈基准已丢，载入软件记忆供 0x95 写回
    loadPositionMemory();
    qCInfo(lcBus) << "汇川控制器初始化: 调度节拍" << kTickMs << "ms, 控制帧间隔" << kBusGapMs
                  << "ms, 运动查询间隔" << kPollGapMs << "ms, 控制后查询间隔" << kCtrlToPollGapMs
                  << "ms, 空闲间隔" << kIdleGapMs << "ms, 位置回包超时" << kPosReplyTimeout
                  << "ms, 队列上限" << kMaxTxQueue;

    timer = new QTimer(this);
    // 调度节拍 10ms：每个节拍最多发一帧。
    // 发送规则：上一帧发出/回包到达后至少空闲 kBusGapMs；
    // 有位置查询在途时什么都不发，直到回包或超时，保证总线上同一时刻只有一问一答。
    timer->setInterval(kTickMs);
    busIdle.start();
    posReplyWait.start();
    statWindow.start();



    connect(timer, &QTimer::timeout, this, &ScanControlHuiChuan::performTasks);

    // 意外断线后自动重连：网关/网络恢复后无需人工点“连接”
    reconnectTimer = new QTimer(this);
    reconnectTimer->setSingleShot(true);
    reconnectTimer->setInterval(5000);
    connect(reconnectTimer, &QTimer::timeout, this, &ScanControlHuiChuan::tryAutoReconnect);

    connectTimeoutTimer = new QTimer(this);
    connectTimeoutTimer->setSingleShot(true);
    connectTimeoutTimer->setInterval(15000);
    connect(connectTimeoutTimer, &QTimer::timeout, this, [this]{
        if (!tcpSocket || userDisconnect)
            return;
        const QAbstractSocket::SocketState state = tcpSocket->state();
        if (state != QAbstractSocket::HostLookupState
            && state != QAbstractSocket::ConnectingState)
            return;
        qCWarning(lcBus) << "自动重连超时，中止本次连接";
        tcpSocket->abort();
        scheduleReconnect("连接超时");
    });

    // 连接建立后的数据验证：kConnVerifyMs 内没收到网关任何数据就判定为无效连接
    // (例如被代理/VPN TUN 接管：TCP 1ms 就连上，但永远没有数据回来了)
    connVerifyTimer = new QTimer(this);
    connVerifyTimer->setSingleShot(true);
    connVerifyTimer->setInterval(kConnVerifyMs);
    connect(connVerifyTimer, &QTimer::timeout, this, [this]{
        if (!tcpSocket || userDisconnect || connValidated)
            return;
        if (tcpSocket->state() != QAbstractSocket::ConnectedState)
            return;
        connectionRejected = true;
        qCWarning(lcBus) << "连接验证失败: TCP 建立后" << kConnVerifyMs
                         << "ms 内未收到网关任何数据(RX 0字节)，判定连接无效，主动断开并计入重连失败"
                         << "本地" << tcpSocket->localAddress().toString()
                         << "目标" << PlcIP << PlcPort
                         << "WLAN状态" << wlanInterfacesState()
                         << "请检查 Wi-Fi 是否断开、是否被代理/VPN(TUN)接管";
        tcpSocket->abort();
    });

    // 可信坐标每秒落盘一次（位置变化超过 0.005mm 才写盘），
    // 避免程序被强杀/电脑断电后位置记忆过期导致下次启动对齐到旧坐标。
    positionSaveTimer = new QTimer(this);
    positionSaveTimer->setInterval(1000);
    connect(positionSaveTimer, &QTimer::timeout, this, [this]{
        bool changed = false;
        if (hasLastX && !anchorPendingX && qAbs(lastXmm - absMemX) > 0.005) {
            absMemX = lastXmm;
            absMemValidX = true;
            changed = true;
        }
        if (hasLastY && !anchorPendingY && qAbs(lastYmm - absMemY) > 0.005) {
            absMemY = lastYmm;
            absMemValidY = true;
            changed = true;
        }
        // 静止状态变化也要落盘：用于下次启动判断“位置不符”是否可按记忆坐标重新锚定。
        // 尚未收到过位置(hasLast=false)不动这个标记，避免把上次保存的静止状态覆盖掉。
        if (hasLastX) {
            const bool idleNowX = !isAxisMotionActive(2);
            if (idleNowX != savedIdleX) {
                savedIdleX = idleNowX;
                changed = true;
            }
        }
        if (hasLastY) {
            const bool idleNowY = !isAxisMotionActive(1);
            if (idleNowY != savedIdleY) {
                savedIdleY = idleNowY;
                changed = true;
            }
        }
        if (changed)
            savePositionMemory();
    });
    positionSaveTimer->start();

    // 设置零点前的停稳确认节拍：轮询保持运行，观察位置是否连续无变化
    zeroWaitTimer = new QTimer(this);
    zeroWaitTimer->setInterval(100);
    connect(zeroWaitTimer, &QTimer::timeout, this, [this]{
        if (!zeroWaitActive) {
            zeroWaitTimer->stop();
            return;
        }
        if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
            cancelZeroWait("网关断开");
            return;
        }
        const qint64 xAge = (hasLastX && statX.sinceUpdate.isValid()) ? statX.sinceUpdate.elapsed() : -1;
        const qint64 yAge = (hasLastY && statY.sinceUpdate.isValid()) ? statY.sinceUpdate.elapsed() : -1;
        // 必须看到两轴都出现了“点击设零之后”的新位置回包，不能只凭点击前的旧值判断已经停稳
        const bool xSeenAfterClick = posUpdateSeqX > zeroClickSeqX;
        const bool ySeenAfterClick = posUpdateSeqY > zeroClickSeqY;
        const bool fresh = xAge >= 0 && xAge <= kZeroFreshMs
                && yAge >= 0 && yAge <= kZeroFreshMs
                && xSeenAfterClick && ySeenAfterClick;
        if (!fresh) {
            // 没有新鲜位置回包无法确认是否停稳：以当前值重新开始稳定计时
            zeroRefX = lastXmm;
            zeroRefY = lastYmm;
            zeroStableSince.restart();
        } else if (qAbs(lastXmm - zeroRefX) > 0.05 || qAbs(lastYmm - zeroRefY) > 0.05) {
            // 仍在移动/减速滑行：更新参考位置并重新计时
            zeroRefX = lastXmm;
            zeroRefY = lastYmm;
            zeroStableSince.restart();
        }
        if (fresh && zeroStableSince.elapsed() >= kZeroStableMs) {
            qCInfo(lcBus) << "设置零点: 已确认电机停稳 X=" << lastXmm << "mm Y=" << lastYmm
                          << "mm 连续" << zeroStableSince.elapsed() << "ms 无变化"
                          << "共等待" << zeroWaitElapsed.elapsed() << "ms";
            zeroWaitTimer->stop();
            zeroWaitActive = false;
            executeZeroSequence();
            return;
        }
        if (zeroWaitElapsed.elapsed() >= kZeroWaitTimeoutMs) {
            qCCritical(lcBus) << "设置零点取消: 等待电机停稳超时" << kZeroWaitTimeoutMs
                              << "ms，位置仍不稳定或回包异常 X=" << lastXmm << "mm Y=" << lastYmm
                              << "mm X反馈" << xAge << "ms Y反馈" << yAge
                              << "ms，请等待电机完全停稳后重试";
            zeroWaitTimer->stop();
            zeroWaitActive = false;
        }
    });

    timer->start();
    tcpSocket=new QTcpSocket(this);

}



// “运动中”判定：按轴独立判断，任一轴处于运动中就算运动状态。
// 单轴：位置模式目标还没到(全程高频)、或运动指令后 kActiveHoldMs 窗口内、或位置仍在变化。
// 这样两轴同时运动（回原/第一点/自由运动）时不会把其中一轴降成心跳轮询。
bool ScanControlHuiChuan::isAxisMotionActive(quint8 axisId) const
{
    if (axisId != 1 && axisId != 2)
        return false;
    if (axisHasTarget[axisId])
        return true;
    if (sinceAxisCmd[axisId].isValid() && sinceAxisCmd[axisId].elapsed() < kActiveHoldMs)
        return true;
    return sinceAxisMove[axisId].isValid() && sinceAxisMove[axisId].elapsed() < kActiveHoldMs;
}

bool ScanControlHuiChuan::isMotionActive() const
{
    // 结束停机等位置停稳、设零等位置停稳期间保持高频轮询，
    // 尽快拿到停稳后的新位置回包，避免用旧坐标做基准对齐。
    if (stopSettleActive || zeroWaitActive)
        return true;
    return isAxisMotionActive(1) || isAxisMotionActive(2);
}


void ScanControlHuiChuan::performTasks()
{
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        // 断线期间每 5 秒提醒一次，避免完全静默导致无法判断是断线还是卡死
        if (statWindow.elapsed() >= 5000) {
            statWindow.restart();
            qCWarning(lcBus) << "调度器: 网关未连接, 状态"
                             << (tcpSocket ? lockeLog::socketStateName(tcpSocket->state())
                                           : QString::fromUtf8("socket 不存在"))
                             << "目标" << PlcIP << PlcPort << "队列" << txQueue.size();
        }
        return;
    }

    if (statWindow.elapsed() >= kStatIntervalMs) {
        reportStats();
    }

    // 点动状态变化只会把速度帧入队，不直接写 socket
    perfromJogTasks();
    checkJogCollision();
    checkStopSettle();

    // 位置查询在途：等回包；超时或“收到坏回包且静默50ms仍解析不出”则结束本次等待
    if (waitingPosReply) {
        const qint64 waitedMs = posReplyWait.elapsed();
        const bool rxDuringWait = sinceLastRxBytes.isValid()
                && sinceLastRxBytes.elapsed() <= waitedMs;
        const bool timedOut = waitedMs >= kPosReplyTimeout;
        // 坏回包提前释放总线：已收到字节(>=8)且距最后一次 RX 已静默 kBadReplyQuietMs，
        // 期间仍没有解析出任何位置帧 → 判定本帧不可恢复，不再干等满 300ms 超时
        const bool earlyBad = !timedOut && rxDuringWait
                && waitedMs >= kBadReplyQuietMs
                && sinceLastRxBytes.elapsed() >= kBadReplyQuietMs
                && lastRxSample.size() >= 8;
        if (!timedOut && !earlyBad) {
            return;
        }
        AxisStats& stat = axisStat(lastQueriedAxisId);
        stat.timeouts++;
        stat.timeoutStreak++;
        // 等待期间是否收到过 TCP 字节：
        //   收到却解析不出来 → 疑似回包被网关改坏；完全没收到 → 无回包
        const bool hadRxBytes = rxDuringWait;
        if (hadRxBytes) {
            stat.badReplies++;
            stat.cumBadReplies++;
        } else {
            stat.noReply++;
            stat.cumNoReply++;
        }
        const char* axisName = (lastQueriedAxisId == 2) ? "X" : "Y";
        const QString rxHint = hadRxBytes
                ? QString::fromUtf8("期间收到但解析失败 RX样本:%1 (已静默%2ms%3)")
                      .arg(QString::fromLatin1(lastRxSample.toHex(' ').toUpper()))
                      .arg(sinceLastRxBytes.elapsed())
                      .arg(earlyBad ? QString::fromUtf8("，提前释放总线") : QString())
                : QString::fromUtf8("期间未收到任何字节");
        if (stat.timeoutStreak >= kTimeoutWarnStreak && !stat.timeoutWarned) {
            // 每个 10 秒窗口每轴最多告警一次，避免连续坏帧时刷屏（统计行仍每窗口输出）
            stat.timeoutWarned = true;
            qCWarning(lcBus) << axisName << "轴位置查询连续超时" << stat.timeoutStreak << "次"
                             << "(单次等待上限" << kPosReplyTimeout << "ms, 坏回包静默"
                             << kBadReplyQuietMs << "ms 提前释放)，检查该轴电机供电/485 接线/网关"
                             << "本次等待" << waitedMs << "ms" << rxHint;
        } else {
            qCDebug(lcBus) << axisName << "轴位置查询超时"
                           << (earlyBad ? QString::fromUtf8("(坏回包静默提前释放)")
                                        : QString("(%1ms超时)").arg(kPosReplyTimeout))
                           << "等待" << waitedMs << "ms" << rxHint;
        }
        waitingPosReply = false;
        missedPosReplyCount++;
        busIdle.restart();
    }

    // 2.5s 内有运动指令视为“运动中”：高频轮询；否则降频到 2Hz。
    // 长行程超过 2.5s 后，只要主动轴位置还在变化，仍继续保持“运动中”。
    const bool motionActive = isMotionActive();

    // 控制指令优先，指令之间的间隔始终用较短的 kBusGapMs
    if (!txQueue.isEmpty()) {
        if (busIdle.elapsed() < kBusGapMs)
            return;
        writeFrame(txQueue.dequeue());
        return;
    }

    // 运动指令刚发出：先让驱动器启动，暂不安排位置查询
    if (motionActive && sinceMotionCmd.elapsed() < kCmdQuietMs) {
        return;
    }

    if (busIdle.elapsed() < (motionActive ? kPollGapMs : kIdleGapMs))
        return;
    // 控制指令刚写出后给网关/485 回显与应答留出安全间隔，避免查询帧和控制帧/回显撞车
    if (sinceLastCtrlFrame.isValid() && sinceLastCtrlFrame.elapsed() < kCtrlToPollGapMs)
        return;

    // 设零等特殊序列期间暂停位置轮询
    if (!pushsend) {
        updataCurrentPos();
    }
}


void ScanControlHuiChuan::enqueueFrame(const QByteArray& frame, bool urgent)
{
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcBus) << "网关未连接，指令未发送:" << describeFrame(frame)
                         << "状态" << (tcpSocket ? lockeLog::socketStateName(tcpSocket->state())
                                                 : QString::fromUtf8("socket 不存在"))
                         << "hex:" << frame.toHex(' ').toUpper();
        return;
    }
    if (txQueue.size() >= kMaxTxQueue) {
        statQueueDrops++;
        qCWarning(lcBus) << "发送队列已满(" << kMaxTxQueue << ")，丢弃最旧指令:"
                         << describeFrame(txQueue.head())
                         << "hex:" << txQueue.head().toHex(' ').toUpper();
        txQueue.dequeue();
    }
    if (urgent) {
        txQueue.prepend(frame);
    } else {
        txQueue.enqueue(frame);
    }
    statQueuePeak = qMax(statQueuePeak, txQueue.size());
}


// 新运动指令要下发时，把该轴还排在队列里没发出去的 0x80 丢掉：
// 0x80 一旦写出就会清掉驱动器多圈计数，后面的绝对坐标全部错位，
// 界面也会因为读数作废而停在原地。马上要动电机，本来就不该再断使能。
void ScanControlHuiChuan::dropPendingMotorOff(quint8 motorId)
{
    for (int i = txQueue.size() - 1; i >= 0; --i) {
        const QByteArray& f = txQueue.at(i);
        if (f.size() >= 3 && quint8(f[1]) == 0x80 && quint8(f[2]) == motorId) {
            qCInfo(lcBus) << (motorId == 0x02 ? "X" : "Y")
                          << "轴马上要发运动指令，丢弃尚未发出的 0x80 断使能";
            txQueue.removeAt(i);
        }
    }
}

// 0x80/0x81/0x19/0x76 写出后的统一清理：
// 清除该轴的未完成目标、指令/移动时间窗、等待坐标对齐的暂存目标以及点动跟踪。
// 队列路径(writeFrame)和断线/退出直写路径(releaseMotorsDirect)共用，避免状态残留。
void ScanControlHuiChuan::resetAxisMotionState(quint8 motorId, const char* reason)
{
    const bool all = (motorId != 1 && motorId != 2);
    const int from = all ? 1 : motorId;
    const int to   = all ? 2 : motorId;
    bool resetJog = all;
    for (int id = from; id <= to; ++id) {
        axisHasTarget[id] = false;
        axisTargetSwMm[id] = 0.0;
        sinceAxisCmd[id].invalidate();
        sinceAxisMove[id].invalidate();
        sinceAxisStop[id].restart();
        axisStopSettled[id] = false;
        if (hasPendingMotion[id]) {
            hasPendingMotion[id] = false;
            qCInfo(lcBus) << (id == 2 ? "X" : "Y")
                          << "轴取消暂存的位置目标(" << reason << ")";
        }
        if (jogAxisId == id) {
            jogAxisId = 0;
            jogCollisionStopped = false;
            jogHasPos = false;
            resetJog = true;
        }
    }
    if (resetJog) {
        // 电机被停止/断使能/重启后旧的点动按键状态不再有效，避免松开时再发速度指令
        if (axisJog != NotAxisJog) {
            axisJog = NotAxisJog;
            lastAxisJog = NotAxisJog;
        }
    }
    if (all) {
        sinceMotionCmd.invalidate();
        nextActiveQueryAxis = 2;
    }
}


bool ScanControlHuiChuan::writeFrame(const QByteArray& frame)
{
    const quint8 cmd = frame.size() >= 2 ? quint8(frame[1]) : 0;
    // 0x80 真正发出去的这一刻，驱动器就会清掉多圈计数：
    // 必须在写 socket 之前把软件侧最后可信位置记下来，供下一帧位置回包重建 offset。
    if (cmd == 0x80)
        rememberPositionBeforeOff(frame.size() >= 3 ? quint8(frame[2]) : quint8(0x00));

    const qint64 written = tcpSocket->write(frame);
    tcpSocket->flush();
    busIdle.restart();
    if (written == frame.size())
        sinceLastTxFrame.restart();
    const bool isPoll = (cmd == 0x92);
    if (!isPoll)
        sinceLastCtrlFrame.restart();
    // 记录运动指令：决定后续轮询节奏(运动中/空闲)以及按轴优先查询
    if (cmd == 0xA4 || cmd == 0xA2) {
        sinceMotionCmd.restart();
        const quint8 id = frame.size() >= 3 ? quint8(frame[2]) : 0;
        if (id == 1 || id == 2) {
            sinceAxisCmd[id].restart();
            if (cmd == 0xA2) {
                // 速度模式(点动)没有位置目标：清掉旧目标，靠指令/移动时间窗维持高频
                axisHasTarget[id] = false;
            } else {
                sinceAxisMove[id].invalidate();
            }
        }
        sinceOtherAxisQuery.invalidate();
    }
    // 停止/断使能/设零重启会取消尚未完成的位置目标，结束高频轮询状态
    if (cmd == 0x81 || cmd == 0x80 || cmd == 0x19 || cmd == 0x76) {
        const quint8 id = frame.size() >= 3 ? quint8(frame[2]) : 0;
        resetAxisMotionState(id, "停止/断使能/设零");
    }
    if (cmd == 0x80) {
        const quint8 id = frame.size() >= 3 ? quint8(frame[2]) : 0;
        if (id == 2) motorOffX = true;
        else if (id == 1) motorOffY = true;
        sinceMotionCmd.invalidate();
    } else if (cmd == 0x88) {
        const quint8 id = frame.size() >= 3 ? quint8(frame[2]) : 0;
        if (id == 2) motorOffX = false;
        else if (id == 1) motorOffY = false;
    }
    if (written != frame.size()) {
        statWriteFails++;
        qCWarning(lcBus) << "写 socket 失败, 应写" << frame.size() << "实际" << written
                         << describeFrame(frame) << "状态"
                         << lockeLog::socketStateName(tcpSocket->state())
                         << "错误代码" << static_cast<int>(tcpSocket->error())
                         << lockeLog::socketErrorName(tcpSocket->error())
                         << tcpSocket->errorString() << "hex:" << frame.toHex(' ').toUpper();
        return false;
    }
    // 正常逐帧日志已精简：不再为每个查询帧写 TX hex/TX 日志（统计看每 10 秒汇总），
    // 只在超时/坏帧/停扫诊断时附带原始样本。控制指令仍保留 INFO 级 TX 描述。
    if (!isPoll) {
        statCmdFrames++;
        qCInfo(lcBus) << "TX" << describeFrame(frame) << "| 队列剩余" << txQueue.size();
    }
    return true;
}


void ScanControlHuiChuan::resetBusState()
{
    qCInfo(lcBus) << "复位总线状态: 丢弃指令" << txQueue.size() << "条, 接收缓冲"
                  << rxBuffer.size() << "字节, 在途位置查询" << waitingPosReply
                  << ", 连续超时 X" << statX.timeoutStreak << "/Y" << statY.timeoutStreak;
    txQueue.clear();
    rxBuffer.clear();
    waitingPosReply = false;
    missedPosReplyCount = 0;
    queryXNext = true;
    cancelZeroWait("断线重连");
    stopSettleActive = false;
    // 断开/重连时把当前可信坐标落盘；若断开瞬间轴是静止的，重连首帧再核对一次位置，
    // 防止断线期间驱动器断电重启导致多圈计数清零。
    const bool wasMotionActive = isMotionActive();
    saveTrustedPositionNow();
    if (!wasMotionActive) {
        startupBaselineCheckX = absMemValidX && !anchorPendingX;
        startupBaselineCheckY = absMemValidY && !anchorPendingY;
    } else {
        startupBaselineCheckX = false;
        startupBaselineCheckY = false;
    }
    jogAxisId = 0;
    jogCollisionStopped = false;
    jogHasPos = false;
    axisJog = NotAxisJog;
    lastAxisJog = NotAxisJog;
    // 重连后位置可能已经变化，不能拿断线前的值做跳变过滤
    hasLastX = false;
    hasLastY = false;
    rejectCountX = 0;
    rejectCountY = 0;
    // 断线前可能发过 0x80，重连后电机状态未知：下一条运动指令前统一补 0x88
    motorOffX = true;
    motorOffY = true;
    busIdle.restart();
    // 断线前的运动状态已失效，重连后先按空闲节奏轮询
    sinceMotionCmd.invalidate();
    for (int id = 1; id <= 2; ++id) {
        sinceAxisCmd[id].invalidate();
        sinceAxisMove[id].invalidate();
        sinceAxisStop[id].invalidate();
        axisStopSettled[id] = true;
        axisHasTarget[id] = false;
        axisTargetSwMm[id] = 0.0;
    }
    nextActiveQueryAxis = 2;
    sinceOtherAxisQuery.invalidate();
    clearPendingMotions("断线重连");
    sinceLastTxFrame.invalidate();
    sinceLastCtrlFrame.invalidate();
    sinceLastRxBytes.invalidate();
    lastRxSample.clear();
    replyRxCaptured = false;
    recentReplyLatencies.clear();
    recentRxSamples.clear();
    cumParseL1 = cumParseL2 = cumParseL3 = 0;
    statL3OffsetMax = 0;
    statX = AxisStats();
    statY = AxisStats();
    statCmdFrames = statWriteFails = statQueueDrops = statQueuePeak = statJunkBytes = 0;
    statParseL1 = statParseL2 = statParseL3 = 0;
    statWindow.start();
}


// 意外断线后延时重连：网关/网络恢复后自动恢复，不需要人工点“连接”。
// 间隔 5 秒，最多 24 次（约 2 分钟）；操作员点“连接/断开”会立即接管。
void ScanControlHuiChuan::scheduleReconnect(const char* reason)
{
    if (userDisconnect || !reconnectTimer)
        return;
    if (reconnectTimer->isActive())
        return;
    if (reconnectAttempts >= 24) {
        qCCritical(lcBus) << "自动重连已停止(" << reason << ")：连续" << reconnectAttempts
                          << "次失败，请检查网关电源/网线后手动点连接";
        return;
    }
    ++reconnectAttempts;
    qCWarning(lcBus) << "将在 5 秒后自动重连(" << reason << ")，第" << reconnectAttempts << "次";
    reconnectTimer->setInterval(5000);
    reconnectTimer->start();
}

void ScanControlHuiChuan::tryAutoReconnect()
{
    if (userDisconnect || !tcpSocket)
        return;

    if (connectTimeoutTimer)
        connectTimeoutTimer->stop();
    if (tcpSocket->state() != QAbstractSocket::UnconnectedState) {
        // 错误后 socket 可能仍停留在 Connected/Closing；先彻底释放，再发起本次连接。
        qCWarning(lcBus) << "清理上一次未结束的 socket 状态:"
                         << lockeLog::socketStateName(tcpSocket->state());
        tcpSocket->abort();
        if (reconnectTimer)
            reconnectTimer->stop();
    }

    // 重连前先检查 WLAN 状态：若 WLAN 已断开，先恢复 Wi-Fi 链路，不直接 connectToHost，
    // 否则 Windows 可能把连接交给代理/VPN TUN(198.18.x) 形成“假连接”。
    const QString wlanState = wlanInterfacesState();
    if (isWlanStateDisconnected(wlanState)) {
        if (!sinceWifiResetAttempt.isValid() || sinceWifiResetAttempt.elapsed() >= 15000) {
            sinceWifiResetAttempt.restart();
            qCWarning(lcBus) << "重连前检测到 WLAN 状态:" << wlanState
                             << "，先尝试重连 Wi-Fi 链路(不直接连网关)";
            resetWifiLink();
        } else {
            qCWarning(lcBus) << "重连前检测到 WLAN 仍未连接(" << wlanState
                             << ")，等待 Wi-Fi 恢复后重试";
        }
        scheduleReconnect("WLAN 未连接");
        if (reconnectTimer && reconnectTimer->isActive()) {
            reconnectTimer->setInterval(3000);
            reconnectTimer->start(3000);
        }
        return;
    }

    // 连续 3 次连不上时尝试恢复 Wi-Fi；无论是否掉线都使用固定热点 Profile。
    if (reconnectAttempts >= 3 && reconnectAttempts % 3 == 0
        && lastWifiResetAttempt != reconnectAttempts) {
        lastWifiResetAttempt = reconnectAttempts;
        qCWarning(lcBus) << "连续" << reconnectAttempts << "次重连失败，尝试重置 Wi-Fi 链路";
        if (resetWifiLink()) {
            qCInfo(lcBus) << "Wi-Fi 已重置，3 秒后继续重连";
            reconnectTimer->start(3000);
            return;
        }
        qCWarning(lcBus) << "Wi-Fi 重置失败，继续直接重连";
    }

    qCInfo(lcBus) << "自动重连网关" << PlcIP << PlcPort << "第" << reconnectAttempts << "次";
    tcpSocket->setProxy(QNetworkProxy::NoProxy);
    tcpSocket->connectToHost(PlcIP, PlcPort);
    connectTimeoutTimer->start();
}


void ScanControlHuiChuan::reportStats()
{
    const qint64 windowMs = qMax<qint64>(1, statWindow.elapsed());

    auto axisLine = [windowMs](const char* name, const AxisStats& s) {
        const QString last = s.sinceUpdate.isValid()
                ? QString("%1ms前").arg(s.sinceUpdate.elapsed())
                : QString("从未");
        const int rate = s.queries > 0 ? s.replies * 100 / s.queries : 0;
        return QString("%1[查询%2 回包%3(%4%) 超时%5 迟到%6 过滤%7 刷新%8Hz 最后更新%9]")
                .arg(name).arg(s.queries).arg(s.replies).arg(rate)
                .arg(s.timeouts).arg(s.late).arg(s.rejects)
                .arg(s.replies * 1000.0 / windowMs, 0, 'f', 1)
                .arg(last);
    };

    auto isStale = [](const AxisStats& s) {
        return !s.sinceUpdate.isValid() || s.sinceUpdate.elapsed() > kStaleMs;
    };

    const qint64 uptimeMs = connectedSince.isValid() ? connectedSince.elapsed() : -1;
    const QString summary = QString("通讯统计 %1s(连接保持%2ms, 状态%3, 队列%4): %5 %6 指令%7 队列峰值%8 写失败%9 队列丢弃%10 非位置字节%11 解析L1/L2/L3=%12/%13/%14 收到未解析X/Y=%15/%16 无回包X/Y=%17/%18")
            .arg(windowMs / 1000.0, 0, 'f', 1)
            .arg(uptimeMs)
            .arg(tcpSocket ? lockeLog::socketStateName(tcpSocket->state()) : QString::fromUtf8("无"))
            .arg(txQueue.size())
            .arg(axisLine("X", statX), axisLine("Y", statY))
            .arg(statCmdFrames).arg(statQueuePeak).arg(statWriteFails)
            .arg(statQueueDrops).arg(statJunkBytes)
            .arg(statParseL1).arg(statParseL2).arg(statParseL3)
            .arg(statX.badReplies).arg(statY.badReplies)
            .arg(statX.noReply).arg(statY.noReply);

    const bool staleX = isStale(statX);
    const bool staleY = isStale(statY);
    // L2/L3 只会在帧头被吃/残帧时命中；网关透明时恒为 0，是配置正确性的直接证据。
    const bool streamDamaged = (statParseL2 > 0 || statParseL3 > 0);
    // 指令应答也会计入非位置字节，只有明显超出正常应答量才告警
    const bool junkFlood = (statJunkBytes > 512);
    const bool abnormal = staleX || staleY
            || statX.timeouts || statY.timeouts
            || statX.rejects || statY.rejects
            || statWriteFails || statQueueDrops
            || streamDamaged || junkFlood;

    if (abnormal) {
        qCWarning(lcBus).noquote() << summary;
        if (staleX) qCWarning(lcPos) << "X 轴位置停更超过" << kStaleMs << "ms，界面显示的 X 不是实时值";
        if (staleY) qCWarning(lcPos) << "Y 轴位置停更超过" << kStaleMs << "ms，界面显示的 Y 不是实时值";
        if (streamDamaged)
            qCWarning(lcBus) << "位置回包降级命中 L2" << statParseL2 << "次/L3" << statParseL3
                             << "次；收到回包但解析失败 X" << statX.badReplies << "次/Y" << statY.badReplies
                             << "次，完全没有回包 X" << statX.noReply << "次/Y" << statY.noReply
                             << "次，网关在改写字节流。请检查工作模式是否为"
                                "TCP Server + 透明传输(不能是 Modbus RTU 转换)，打包时间是否为 0";
        if (junkFlood)
            qCWarning(lcBus) << "窗口内非位置字节" << statJunkBytes
                             << "字节，已超出指令应答的正常量。请检查网关心跳包/注册包/"
                                "主动上报是否关闭、本地回显是否关闭";
    } else {
        qCInfo(lcBus).noquote() << summary;
    }

    // 窗口计数清零；连续超时和最后更新时间跨窗口保留
    for (AxisStats* s : {&statX, &statY}) {
        s->queries = s->replies = s->timeouts = s->late = s->rejects = 0;
        s->badReplies = s->noReply = 0;
        s->timeoutWarned = false;
    }
    statCmdFrames = statWriteFails = statQueueDrops = statJunkBytes = 0;
    statParseL1 = statParseL2 = statParseL3 = 0;
    statQueuePeak = txQueue.size();
    statWindow.start();
}



// 位置回包/通讯异常导致停扫时的现场快照：
//   1) TCP 连接状态、最近收发时间、队列/缓冲、X/Y 通讯与解析统计
//   2) 本机活动网卡与 IPv4
//   3) WiFi 状态（netsh wlan show interfaces）
//   4) 到网关的 ping（丢包/延迟）
// netsh/ping 用异步 QProcess，不阻塞界面；结果回来后再写日志。
void ScanControlHuiChuan::logCommDiagnostics(const QString &reason)
{
    auto ageText = [](const QElapsedTimer &t) -> QString {
        return t.isValid() ? QString::number(t.elapsed()) + QStringLiteral("ms")
                           : QString::fromUtf8("从未");
    };
    auto axisText = [](const QString &name, const AxisStats &s) -> QString {
        const QString since = s.sinceUpdate.isValid()
                ? QString::number(s.sinceUpdate.elapsed()) + QStringLiteral("ms")
                : QString::fromUtf8("从未");
        return QString("本窗口 查询%1 回包%2 超时%3 迟到%4 过滤%5, 连续超时%6, 距上次有效位置%7")
                .arg(s.queries).arg(s.replies).arg(s.timeouts).arg(s.late).arg(s.rejects)
                .arg(s.timeoutStreak).arg(since)
                .prepend(name + "[").append("]");
    };

    const bool connected = tcpSocket && tcpSocket->state() == QAbstractSocket::ConnectedState;
    qCWarning(lcBus) << "通讯诊断[" << reason << "] TCP:"
                     << "网关" << PlcIP << PlcPort
                     << "socket" << lockeLog::socketStateName(tcpSocket ? tcpSocket->state() : QAbstractSocket::UnconnectedState)
                     << "本地" << (connected ? tcpSocket->localAddress().toString() : QStringLiteral("-"))
                     << (connected ? int(tcpSocket->localPort()) : 0)
                     << "对端" << (connected ? tcpSocket->peerAddress().toString() : QStringLiteral("-"))
                     << (connected ? int(tcpSocket->peerPort()) : 0)
                     << "连接保持" << (connectedSince.isValid() ? connectedSince.elapsed() : -1) << "ms"
                     << "socket错误" << (tcpSocket ? static_cast<int>(tcpSocket->error()) : 0)
                     << (tcpSocket ? tcpSocket->errorString() : QStringLiteral("-"));
    qCWarning(lcBus) << "通讯诊断[" << reason << "] 总线:"
                     << "距上次TX" << ageText(sinceLastTxFrame)
                     << "距上次RX" << ageText(sinceLastRxBytes)
                     << "在途查询" << waitingPosReply
                     << "发送队列" << txQueue.size()
                     << "接收缓冲" << rxBuffer.size() << "字节"
                     << "最近RX样本:" << lastRxSample.toHex(' ').toUpper();
    qCWarning(lcBus).noquote()
            << QString("通讯诊断[%1] 统计: %2 %3 解析L1/L2/L3=%4/%5/%6 非位置字节=%7")
               .arg(reason)
               .arg(axisText(QStringLiteral("X"), statX))
               .arg(axisText(QStringLiteral("Y"), statY))
               .arg(statParseL1).arg(statParseL2).arg(statParseL3).arg(statJunkBytes);

    // 数据透传透明度：本次连接累计的完整帧/丢头帧/坏帧/无回包占比。
    // 正常透明网关应几乎全是 L1 完整帧；L2/L3/收到未解析越多说明字节流被改写越重。
    const qint64 cumTotal = cumParseL1 + cumParseL2 + cumParseL3
            + statX.cumBadReplies + statY.cumBadReplies
            + statX.cumNoReply + statY.cumNoReply;
    const double l1Pct = cumTotal > 0 ? 100.0 * double(cumParseL1) / double(cumTotal) : 0.0;
    qCWarning(lcBus).noquote()
            << QString("通讯诊断[%1] 数据透传透明度(本次连接累计): 完整14字节帧L1=%2 丢头可恢复L2=%3 L3=%4(L3最大丢头偏移%5字节) 收到字节但无法解析 X=%6/Y=%7 完全无回包 X=%8/Y=%9 完整帧L1占比=%10 (100=完全透明)")
               .arg(reason)
               .arg(cumParseL1).arg(cumParseL2).arg(cumParseL3).arg(statL3OffsetMax)
               .arg(statX.cumBadReplies).arg(statY.cumBadReplies)
               .arg(statX.cumNoReply).arg(statY.cumNoReply)
               .arg(l1Pct, 0, 'f', 1);

    // 网络波动：最近若干次“位置查询发出 → 第一次收到 TCP 字节”的延迟分布与相邻抖动
    if (!recentReplyLatencies.isEmpty()) {
        const int n = recentReplyLatencies.size();
        qint64 mn = recentReplyLatencies.first();
        qint64 mx = mn;
        qint64 sum = 0;
        qint64 jitterSum = 0;
        qint64 maxDelta = 0;
        for (int k = 0; k < n; ++k) {
            const qint64 v = recentReplyLatencies.at(k);
            mn = qMin(mn, v);
            mx = qMax(mx, v);
            sum += v;
            if (k > 0) {
                const qint64 d = qAbs(v - recentReplyLatencies.at(k - 1));
                jitterSum += d;
                maxDelta = qMax(maxDelta, d);
            }
        }
        const double avg = double(sum) / n;
        const double jitter = n > 1 ? double(jitterSum) / (n - 1) : 0.0;
        qCWarning(lcBus).noquote()
                << QString("通讯诊断[%1] 网络波动(查询→首包, 最近%2次): 最小%3ms 平均%4ms 最大%5ms 相邻抖动均值%6ms 最大抖动%7ms")
                   .arg(reason).arg(n).arg(mn)
                   .arg(avg, 0, 'f', 1).arg(mx)
                   .arg(jitter, 0, 'f', 1).arg(maxDelta);
    } else {
        qCWarning(lcBus) << "通讯诊断[" << reason << "] 网络波动: 尚无位置回包延迟样本";
    }

    // 最近几条原始 RX 样本：直观看出是否是“只坏帧头”的确定性改写
    QStringList rxSamples;
    for (const QByteArray &b : recentRxSamples)
        rxSamples << QString::fromLatin1(b.toHex(' ').toUpper());
    qCWarning(lcBus).noquote()
            << QString("通讯诊断[%1] 最近RX原始样本(最多3条): %2")
               .arg(reason)
               .arg(rxSamples.isEmpty() ? QString::fromUtf8("(无)") : rxSamples.join(QStringLiteral(" ; ")));

    // 本机网卡：哪个网卡有 IPv4、是否 Up/Running
    const QList<QNetworkInterface> ifaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &ni : ifaces) {
        const auto flags = ni.flags();
        const bool up = flags.testFlag(QNetworkInterface::IsUp);
        const bool running = flags.testFlag(QNetworkInterface::IsRunning);
        if (!up && !running)
            continue;
        QStringList ipv4s;
        for (const QNetworkAddressEntry &ae : ni.addressEntries()) {
            if (ae.ip().protocol() == QAbstractSocket::IPv4Protocol)
                ipv4s << ae.ip().toString();
        }
        qCWarning(lcBus) << "通讯诊断[" << reason << "] 网卡:"
                         << ni.humanReadableName() << "/" << ni.name()
                         << "Up" << up << "Running" << running
                         << "IPv4" << ipv4s.join(",");
    }

    // WiFi 状态（异步，避免卡界面）
    QProcess *wifiProc = new QProcess(this);
    connect(wifiProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, wifiProc, reason](int exitCode, QProcess::ExitStatus status) {
        const QString out = compactProcOutput(wifiProc->readAllStandardOutput());
        qCWarning(lcBus).noquote()
                << QString("通讯诊断[%1] WiFi(netsh wlan show interfaces): exit=%2 %3 %4")
                   .arg(reason)
                   .arg(exitCode)
                   .arg(status == QProcess::NormalExit ? QString::fromUtf8("正常退出") : QString::fromUtf8("异常退出"))
                   .arg(out.isEmpty() ? QString::fromUtf8("(无输出)") : out);
        wifiProc->deleteLater();
    });
    connect(wifiProc, &QProcess::errorOccurred, this,
            [wifiProc, reason](QProcess::ProcessError err) {
        qCWarning(lcBus) << "通讯诊断[" << reason << "] WiFi 查询失败: QProcess error" << int(err)
                         << wifiProc->errorString();
        wifiProc->deleteLater();
    });
    wifiProc->start("netsh", QStringList() << "wlan" << "show" << "interfaces");

    // 到网关的 ping（异步）：判断网络/WiFi 链路是否丢包或延迟异常
    QProcess *pingProc = new QProcess(this);
    connect(pingProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, pingProc, reason](int exitCode, QProcess::ExitStatus status) {
        const QString out = compactProcOutput(pingProc->readAllStandardOutput(), 800);
        qCWarning(lcBus).noquote()
                << QString("通讯诊断[%1] ping网关 %2: exit=%3 %4 %5")
                   .arg(reason)
                   .arg(PlcIP)
                   .arg(exitCode)
                   .arg(status == QProcess::NormalExit ? QString::fromUtf8("正常退出") : QString::fromUtf8("异常退出"))
                   .arg(out.isEmpty() ? QString::fromUtf8("(无输出)") : out);
        pingProc->deleteLater();
    });
    connect(pingProc, &QProcess::errorOccurred, this,
            [pingProc, reason](QProcess::ProcessError err) {
        qCWarning(lcBus) << "通讯诊断[" << reason << "] ping 失败: QProcess error" << int(err)
                         << pingProc->errorString();
        pingProc->deleteLater();
    });
    pingProc->start("ping", QStringList() << "-n" << "4" << "-w" << "1000" << PlcIP);
}


void ScanControlHuiChuan::updataCurrentPos()
{

    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        return;
    }

    // 在途/超时判断已在 performTasks 里统一处理，这里只负责发查询帧
    if (waitingPosReply) {
        return;
    }

    // 选中本次要查的轴：
    //   - 两轴都在运动(回原/第一点/自由运动)：两轴交替高频轮询，都不降成心跳；
    //   - 只有一轴运动：优先查运动轴，另一轴按心跳刷新；
    //   - 都空闲：两轴轮流查。
    quint8 axisId = 0;
    const bool activeX = isAxisMotionActive(2);
    const bool activeY = isAxisMotionActive(1);
    if (activeX && activeY) {
        axisId = (nextActiveQueryAxis == 1) ? 1 : 2;
        nextActiveQueryAxis = (axisId == 2) ? 1 : 2;
    } else if (activeX || activeY) {
        const quint8 activeId = activeX ? 2 : 1;
        const quint8 otherId = (activeId == 2) ? 1 : 2;
        const AxisStats& other = axisStat(otherId);
        // 另一轴连续超时(可能未上电/断线)时把心跳放宽到 3s，避免白白占用总线
        const int refreshMs = other.timeoutStreak >= kTimeoutWarnStreak
                ? 2000 : kOtherAxisRefreshMs;
        const bool otherStale = !other.sinceUpdate.isValid()
                || other.sinceUpdate.elapsed() > refreshMs;
        // 另一轴每次心跳最多只让出一次查询机会：
        // 即使它回包一直解析失败(sinceUpdate 不刷新)，也不能连续抢走总线、
        // 把真正在运动的轴饿到 1Hz 以下。
        const bool otherQueryDue = !sinceOtherAxisQuery.isValid()
                || sinceOtherAxisQuery.elapsed() >= refreshMs;
        if (otherStale && otherQueryDue) {
            axisId = otherId;
            sinceOtherAxisQuery.restart();
        } else {
            axisId = activeId;
        }
    } else {
        axisId = queryXNext ? 2 : 1;      // 2 = X轴电机, 1 = Y轴电机
        queryXNext = !queryXNext;
    }
    lastQueriedAxisId = axisId;

    QByteArray frame92;
    frame92.append(0x3E);
    frame92.append(0x92);
    frame92.append(static_cast<char>(axisId));
    frame92.append(static_cast<char>(0x00));
    frame92.append(calculateChecksum(frame92));

    if (writeFrame(frame92)) {
        waitingPosReply = true;
        replyRxCaptured = false;
        posReplyWait.restart();
        axisStat(axisId).queries++;
    } else {
        waitingPosReply = false;
    }
}





void ScanControlHuiChuan::perfromJogTasks()
{
    // 状态没变就什么都不做：
    //   按住期间 axisJog 一直是 *Pressed，一次速度命令足以让电机持续转，
    //   不需要每个 tick 重复发(原代码会重发，挤占网关并干扰回包)。
    //   松开瞬间 axisJog 变成 *Released，下面 switch 会发 0 速停止命令。
    if (axisJog == lastAxisJog) return;

    if (axisInch != AxisJog::NotAxisJog) {
        // 寸动模式接管中，不处理点动
        return;
    }

    const int motorIdY = 0x01;   // Y 轴电机
    const int motorIdX = 0x02;   // X 轴电机

    // 反转后让按键和屏幕方向对齐：
    //   X 轴电机 +方向 默认与 UI +X 反相 -> 默认 X+ 按 -speed；勾选 invertXAxis 后改成 +speed
    //   Y 轴电机 +方向 默认与 UI +Y 同相 -> 默认 Y+ 按 +speed；勾选 invertYAxis 后改成 -speed
    const int xPlusSpeed = invertXAxis ?  static_cast<int>(speed) : -static_cast<int>(speed);
    const int xMinusSpeed = -xPlusSpeed;
    const int yPlusSpeed = invertYAxis ? -static_cast<int>(speed) :  static_cast<int>(speed);
    const int yMinusSpeed = -yPlusSpeed;

    auto sendJog = [this](quint8 id, int speedValue) {
        sendCommandTcp(id, speedValue, 0xA2);
        if (speedValue == 0) {
            if (jogAxisId == id) {
                jogAxisId = 0;
                jogCollisionStopped = false;
                jogHasPos = false;
            }
        } else {
            jogAxisId = id;
            jogSpeedSign = speedValue > 0 ? 1 : -1;
            jogCollisionStopped = false;
            jogHasPos = false;
            jogBestPos = 0.0;
            jogElapsed.restart();
            jogProgressSince.start();
            qCInfo(lcUi) << "点动保护启动: 轴" << (id == 1 ? "Y" : "X")
                         << "方向" << (speedValue > 0 ? "+" : "-")
                         << "速度" << (speedValue / 6000.0) << "mm/s";
        }
    };

    switch (axisJog) {
    case XJogAddPressed:    sendJog(motorIdX, xPlusSpeed);  break;
    case XJogSubPressed:    sendJog(motorIdX, xMinusSpeed); break;
    case XJogAddReleased:
    case XJogSubReleased:   sendJog(motorIdX, 0);           break;

    case YJogAddPressed:    sendJog(motorIdY, yPlusSpeed);  break;
    case YJogSubPressed:    sendJog(motorIdY, yMinusSpeed); break;
    case YJogAddReleased:
    case YJogSubReleased:   sendJog(motorIdY, 0);           break;

    case NotAxisJog:        break;
    default:
        qCWarning(lcUi) << "点动: Z/R 轴暂不支持, 状态" << axisJog;
        break;
    }


    lastAxisJog = axisJog;
}

// 点动(0xA2 速度模式)防撞/堵转保护：
// 按下后宽限 kJogCollisionGraceMs；反馈新鲜期间，若位置在指令方向上长时间没有新进展
// (顶住不动)或反向回弹超过 kJogCollisionReboundMm，立即发 0x81 停止该轴。
void ScanControlHuiChuan::checkJogCollision()
{
    if (jogAxisId != 1 && jogAxisId != 2)
        return;
    if (jogCollisionStopped)
        return;

    const AxisStats& st = axisStat(static_cast<quint8>(jogAxisId));
    const qint64 age = st.sinceUpdate.isValid() ? st.sinceUpdate.elapsed() : -1;
    const bool hasPos = (jogAxisId == 2) ? hasLastX : hasLastY;
    const bool anchorPending = (jogAxisId == 2) ? anchorPendingX : anchorPendingY;
    if (!hasPos || anchorPending || age < 0 || age > kJogCollisionRecentFeedbackMs) {
        // 回包不新鲜：无法区分“没动”和“丢帧”，重新开始进展计时，不判碰撞
        jogHasPos = false;
        jogProgressSince.restart();
        return;
    }

    const double pos = (jogAxisId == 2) ? lastXmm : lastYmm;
    if (!jogHasPos) {
        jogHasPos = true;
        jogBestPos = pos;
        jogProgressSince.restart();
    }
    bool rebound = false;
    if (jogSpeedSign > 0) {
        if (pos > jogBestPos + 0.05) {
            jogBestPos = pos;
            jogProgressSince.restart();
        } else if (pos < jogBestPos - kJogCollisionReboundMm) {
            rebound = true;
        }
    } else {
        if (pos < jogBestPos - 0.05) {
            jogBestPos = pos;
            jogProgressSince.restart();
        } else if (pos > jogBestPos + kJogCollisionReboundMm) {
            rebound = true;
        }
    }

    const qint64 elapsed = jogElapsed.isValid() ? jogElapsed.elapsed() : 0;
    const qint64 noProgressMs = jogProgressSince.isValid() ? jogProgressSince.elapsed() : 0;
    if (elapsed < kJogCollisionGraceMs)
        return;
    const bool stalled = noProgressMs >= kJogCollisionNoProgressMs;
    if (!rebound && !stalled)
        return;

    jogCollisionStopped = true;
    const char* axisName = (jogAxisId == 2) ? "X" : "Y";
    qCCritical(lcUi) << "点动" << axisName << "轴疑似碰撞/堵转，立即停止:"
                     << (rebound ? "检测到回弹/反向移动" : "长时间无进展")
                     << "位置" << pos << "mm 最好" << jogBestPos << "mm"
                     << "点动持续" << elapsed << "ms 无进展" << noProgressMs
                     << "ms 反馈" << age << "ms 速度"
                     << (jogSpeedSign * speed / 6000.0) << "mm/s";
    // 立即插队发 0x81 停止该轴；松开按键后速度 0 指令照常发送
    QByteArray frame;
    frame.append(static_cast<char>(0x3E));
    frame.append(static_cast<char>(0x81));
    frame.append(static_cast<char>(jogAxisId));
    frame.append(static_cast<char>(0x00));
    frame.append(static_cast<char>(calculateChecksum(frame)));
    enqueueFrame(frame, true);
}




void ScanControlHuiChuan::sendCommandTcp(quint8 motorId, int speedValue,int cmd) {

    ++motionCommandSeq;
    cancelZeroWait("收到速度指令");
    // 点动/速度指令操作员主动接管该轴：取消因等待坐标对齐而暂存的旧位置目标，
    // 避免对齐完成后旧目标自动下发造成意外运动
    if ((motorId == 1 || motorId == 2) && hasPendingMotion[motorId]) {
        hasPendingMotion[motorId] = false;
        qCInfo(lcBus) << (motorId == 0x02 ? "X" : "Y")
                      << "轴取消暂存的位置目标(点动/速度指令覆盖)";
    }

    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcBus) << "点动/速度指令未发送: 网关未连接, 电机" << motorId << "速度" << speedValue / 6000.0;
        return;
    }

    // 点动/速度指令同样属于运动：清掉静止标记并落盘
    if (motorId == 2 && savedIdleX) {
        savedIdleX = false;
        savePositionMemory();
    } else if (motorId == 1 && savedIdleY) {
        savedIdleY = false;
        savePositionMemory();
    }

    // 构造帧命令部分（同串口逻辑）
    QByteArray frame;
    frame.append(static_cast<char>(0x3E));      // 帧头
    frame.append(static_cast<char>(cmd));      // 命令
    frame.append(static_cast<char>(motorId));   // 电机ID
    frame.append(static_cast<char>(0x04));      // 数据长度
    quint8 cmdSum = calculateChecksum(frame);   // 校验和
    frame.append(static_cast<char>(cmdSum));

    // 数据部分
    QByteArray dataFrame;
    quint8* bytes = reinterpret_cast<quint8*>(&speedValue);
    dataFrame.append(static_cast<char>(bytes[0]));
    dataFrame.append(static_cast<char>(bytes[1]));
    dataFrame.append(static_cast<char>(bytes[2]));
    dataFrame.append(static_cast<char>(bytes[3]));
    quint8 dataSum = calculateChecksum(dataFrame);
    dataFrame.append(static_cast<char>(dataSum));

    // 合并帧并入队，由调度器串行发出
    frame.append(dataFrame);
    qCInfo(lcBus) << "点动速度指令入队: 电机" << motorId << "速度"
                  << (speedValue / 6000.0) << "mm/s, hex:" << frame.toHex(' ').toUpper();
    // 若电机处于 0x80 关闭状态，必须先补 0x88，否则速度指令不会执行
    ensureMotorRunning(motorId);
    enqueueFrame(frame);
}

void ScanControlHuiChuan::runPosintion(int64_t angleControl, uint32_t maxSpeed)
{
    ++motionCommandSeq;
    cancelZeroWait("收到位置指令");
    // 运动一开始就把该轴“静止”标记清掉并落盘：若程序在运动中段被强杀，
    // 下次启动只提示位置不符，不会误按旧坐标自动重新锚定。
    if (motorId == 0x02 && savedIdleX) {
        savedIdleX = false;
        savePositionMemory();
    } else if (motorId == 0x01 && savedIdleY) {
        savedIdleY = false;
        savePositionMemory();
    }
    // 0x80 断使能会清驱动器多圈计数；在新坐标基准(offset)还没重建完成前，
    // 旧 posOffset 算出的 0xA4 目标角度是错的，会跑到错误位置撞机。
    // 这里先把目标暂存，等 anchorPositionReference 对齐完成后自动补发。
    if (motorId == 1 || motorId == 2) {
        const bool anchorPending = (motorId == 0x02) ? anchorPendingX : anchorPendingY;
        if (anchorPending) {
            hasPendingMotion[motorId] = true;
            pendingAngleControl[motorId] = angleControl;
            pendingMaxSpeed[motorId] = maxSpeed;
            qCInfo(lcBus) << (motorId == 0x02 ? "X" : "Y")
                          << "轴位置基准尚未对齐(0x80 之后)，暂存位置目标"
                          << (angleControl * 0.01 / 60.0) << "mm 限速"
                          << (maxSpeed / 6000.0) << "mm/s，对齐完成后自动下发";
            return;
        }
    }
    // 不再 clear rxBuffer：A4 命令和位置回包是两条独立的协议帧，
    // parseAngleByChecksum 已经能从混合流里挑出 92/08DA/08D9 帧，
    // 这里粗暴 clear 反而会把还没消费完的位置回包丢掉。
    QByteArray frame;

    // angleControl 是软件坐标（mm*6000），0xA4 要的是驱动器坐标系里的绝对角度：
    // 减掉对齐偏移后，即使 0x80 把驱动器多圈计数清过，走过的距离仍然等于软件坐标差。
    const double offsetMm = (motorId == 0x02) ? posOffsetX : posOffsetY;
    const int64_t driverAngle = angleControl - static_cast<int64_t>(qRound64(offsetMm * 6000.0));

    // 记录该轴的位置目标(软件坐标 mm)：位置模式下只要目标还没到就保持高频轮询，
    // 避免长行程/回原过程中因几帧位置回包丢失就被降成 1~3 秒心跳。
    if (motorId == 1 || motorId == 2) {
        axisHasTarget[motorId] = true;
        axisTargetSwMm[motorId] = angleControl * 0.01 / 60.0;
        sinceAxisCmd[motorId].restart();
        sinceAxisMove[motorId].invalidate();
    }


    /* ---------- CMD FRAME ---------- */
    frame.append(static_cast<char>(0x3E));   // 帧头
    frame.append(static_cast<char>(0xA4));   // 命令
    frame.append(static_cast<char>(motorId));   // 电机ID
    frame.append(static_cast<char>(0x0C));   // 数据长度(12 byte data)

    quint8 cmdSum = calculateChecksum(frame); // CMD[0..3]校验
    frame.append(static_cast<char>(cmdSum));  // CMD_SUM


    /* ---------- DATA FRAME ---------- */
    QByteArray dataFrame;

    // angleControl (8 byte)
    int64_t angleToSend = driverAngle;
    quint8* angleBytes = reinterpret_cast<quint8*>(&angleToSend);
    for(int i = 0; i < 8; ++i){
        dataFrame.append(static_cast<char>(angleBytes[i]));
    }

    // maxSpeed (uint32_t, 4 byte)
    quint8* speedBytes = reinterpret_cast<quint8*>(&maxSpeed);
    for(int i = 0; i < 4; ++i){
        dataFrame.append(static_cast<char>(speedBytes[i]));
    }

    // DATA_SUM
    quint8 dataSum = calculateChecksum(dataFrame); // DATA[0..11]
    dataFrame.append(static_cast<char>(dataSum));

    /* ---------- 拼接总帧 ---------- */
    frame.append(dataFrame);

    /* ---------- 入队发送 ---------- */
    qCInfo(lcBus) << "位置指令入队: 电机" << static_cast<int>(motorId)
                  << "目标" << (angleControl * 0.01 / 60.0) << "mm"
                  << "(驱动器坐标" << (driverAngle * 0.01 / 60.0) << "mm, 偏移"
                  << offsetMm << "mm)"
                  << "限速" << (maxSpeed / 6000.0) << "mm/s"
                  << "hex:" << frame.toHex(' ').toUpper();
    // 若电机处于 0x80 关闭状态，必须先补 0x88，否则位置指令不会执行
    ensureMotorRunning(motorId);
    enqueueFrame(frame);
}



void ScanControlHuiChuan::on_start(){
    qCInfo(lcBus) << "开始: 控制器 on_start 无额外指令，位置目标由主界面下发";
}
void ScanControlHuiChuan::on_stop(){
    qCInfo(lcBus) << "暂停: 汇川控制器 on_stop 不发指令，电机继续执行已下发的目标";
}

// 协议 V2.35：0x80 关闭后电机“仍然回复命令，但不会执行动作”，
// 必须先发 0x88 电机运行，后续 0xA2/0xA4 才会动作。
void ScanControlHuiChuan::ensureMotorRunning(quint8 motorId)
{
    // 排在该轴后面的 0x80 还没发出去就先丢掉了：马上要发运动指令，
    // 再断使能会平白把多圈基准弄丢（并发时会出现 0x80 夹在 0x88 前面）。
    dropPendingMotorOff(motorId);

    bool& off = (motorId == 0x02) ? motorOffX : motorOffY;
    if (!off)
        return;
    QByteArray frame;
    frame.append(static_cast<char>(0x3E));      // 帧头
    frame.append(static_cast<char>(0x88));      // Motor Running：从关闭状态恢复
    frame.append(static_cast<char>(motorId));   // 电机ID
    frame.append(static_cast<char>(0x00));      // 数据长度
    frame.append(static_cast<char>(calculateChecksum(frame)));
    qCInfo(lcBus) << (motorId == 0x02 ? "X" : "Y")
                  << "轴处于电机关闭状态，先发 0x88 恢复运行";
    enqueueFrame(frame);
    off = false;
    // 0x80 之后读数会整体平移，这里不用发 0x95：等下一帧位置回包时
    // 由 anchorPositionReference 重建 offset，0xA4 目标自动减掉它。
}

// 记下软件坐标：0x80 一写出，驱动器的多圈计数就作废了
void ScanControlHuiChuan::rememberPositionBeforeOff(quint8 motorId)
{
    if (motorId == 0x00 || motorId == 0x02) {
        if (hasLastX) { savedSwX = lastXmm; absMemValidX = true; }
        else if (absMemValidX) { savedSwX = absMemX; }
        absMemX = savedSwX;
        anchorPendingX = absMemValidX;
    }
    if (motorId == 0x00 || motorId == 0x01) {
        if (hasLastY) { savedSwY = lastYmm; absMemValidY = true; }
        else if (absMemValidY) { savedSwY = absMemY; }
        absMemY = savedSwY;
        anchorPendingY = absMemValidY;
    }
    savePositionMemory();

    // 从这一刻起，晚于 kAnchorGuardMs 收到的回包才属于新坐标系
    sinceMotorOff.restart();

    auto fmt = [](bool valid, double mm) {
        return valid ? QString::number(mm, 'f', 3) : QString("未知");
    };
    qCInfo(lcBus) << "记忆坐标(断使能后按此对齐): X" << fmt(absMemValidX, savedSwX)
                  << "Y" << fmt(absMemValidY, savedSwY) << "mm";
}

// 0x80 之后驱动器多圈计数被清，读数从 153.2 变成 1.28 这种残值。
// 这里用“断使能前的软件坐标 - 当前读数”重建 offset：
//   软件坐标 = 读数 + offset
// 界面因此连续，且后续 0xA4 目标减掉 offset 后，实际走的距离就等于软件坐标差。
void ScanControlHuiChuan::anchorPositionReference(quint8 axisId, double rawMm)
{
    const bool isX = (axisId == 2);
    bool& pending = isX ? anchorPendingX : anchorPendingY;
    const bool valid = isX ? absMemValidX : absMemValidY;
    const double savedSw = isX ? savedSwX : savedSwY;
    double& offset = isX ? posOffsetX : posOffsetY;
    const char* axisName = isX ? "X" : "Y";

    pending = false;
    if (!valid) {
        offset = 0;
        if (hasPendingMotion[axisId]) {
            hasPendingMotion[axisId] = false;
            qCWarning(lcBus) << axisName << "轴无可信坐标基准，丢弃暂存的位置目标";
        }
        qCWarning(lcBus) << axisName
                         << "轴没有可信坐标基准，断使能后无法对齐，请重新“设置零点”";
        return;
    }

    const double oldOffset = offset;
    offset = savedSw - rawMm;
    qCInfo(lcBus) << axisName << "轴位置基准重新对齐: 断使能前" << QString::number(savedSw, 'f', 3)
                  << "mm, 驱动器读数" << QString::number(rawMm, 'f', 3)
                  << "mm, 偏移" << QString::number(oldOffset, 'f', 3)
                  << "->" << QString::number(offset, 'f', 3);

    // 对齐后软件坐标会跳一段，别让跳变过滤把这帧丢掉
    if (isX) {
        absMemX = savedSw;
        absMemValidX = true;
        hasLastX = false;
        rejectCountX = 0;
    } else {
        absMemY = savedSw;
        absMemValidY = true;
        hasLastY = false;
        rejectCountY = 0;
    }
    // 对齐完成立即落盘(带新 offset 和 pending=false)：
    // 避免对齐后很快强杀/断电，下次启动仍按旧的 released 状态重复对齐到旧坐标。
    savePositionMemory();

    // 有因等待对齐而暂存的位置目标：现在 offset 已更新，用新坐标立即补发
    if (hasPendingMotion[axisId]) {
        const int64_t pendingAngle = pendingAngleControl[axisId];
        const uint32_t pendingSpeed = pendingMaxSpeed[axisId];
        hasPendingMotion[axisId] = false;
        qCInfo(lcBus) << axisName << "轴位置基准已对齐，补发暂存的位置目标"
                      << (pendingAngle * 0.01 / 60.0) << "mm 限速"
                      << (pendingSpeed / 6000.0) << "mm/s";
        const quint8 savedMotorId = motorId;
        motorId = axisId;
        runPosintion(pendingAngle, pendingSpeed);
        motorId = savedMotorId;
    }
}

void ScanControlHuiChuan::clearPendingMotions(const char* reason)
{
    for (int id = 1; id <= 2; ++id) {
        if (hasPendingMotion[id]) {
            hasPendingMotion[id] = false;
            qCInfo(lcBus) << (id == 2 ? "X" : "Y")
                          << "轴取消暂存的位置目标(" << reason << ")";
        }
    }
}

// 把当前可信坐标立即落盘（主界面在每点到位/手动回原到位时调用）
void ScanControlHuiChuan::saveTrustedPositionNow()
{
    if (hasLastX && !anchorPendingX) {
        absMemX = lastXmm;
        absMemValidX = true;
    }
    if (hasLastY && !anchorPendingY) {
        absMemY = lastYmm;
        absMemValidY = true;
    }
    savePositionMemory();
}

void ScanControlHuiChuan::savePositionMemory()
{
    if (!settings)
        return;
    settings->beginGroup("position");
    settings->setValue("validX", absMemValidX);
    settings->setValue("validY", absMemValidY);
    settings->setValue("absX", absMemX);
    settings->setValue("absY", absMemY);
    // 持久化当前对齐偏移：程序异常退出后驱动器未掉电时可直接接续软件坐标
    settings->setValue("offsetX", posOffsetX);
    settings->setValue("offsetY", posOffsetY);
    // 每轴分别记录“是否还等待用新读数重建 offset”，避免一轴已完成另一轴仍 pending 时误判
    settings->setValue("pendingX", anchorPendingX);
    settings->setValue("pendingY", anchorPendingY);
    // 是否处于静止(供下次启动判断位置不符时是否允许按记忆坐标重新锚定)
    settings->setValue("idleX", savedIdleX);
    settings->setValue("idleY", savedIdleY);
    // released 兼容旧配置：表示发过 0x80，重启后驱动器读数已平移，需要重新对齐
    settings->setValue("released", anchorPendingX || anchorPendingY);
    settings->endGroup();
    settings->sync();
}

void ScanControlHuiChuan::loadPositionMemory()
{
    if (!settings)
        return;
    settings->beginGroup("position");
    absMemX = settings->value("absX", 0.0).toDouble();
    absMemY = settings->value("absY", 0.0).toDouble();
    absMemValidX = settings->value("validX", false).toBool();
    absMemValidY = settings->value("validY", false).toBool();
    const bool released = settings->value("released", false).toBool();
    posOffsetX = settings->value("offsetX", 0.0).toDouble();
    posOffsetY = settings->value("offsetY", 0.0).toDouble();
    const bool hasPerAxisPending = settings->contains("pendingX") || settings->contains("pendingY");
    const bool pendingX = hasPerAxisPending ? settings->value("pendingX", false).toBool() : released;
    const bool pendingY = hasPerAxisPending ? settings->value("pendingY", false).toBool() : released;
    savedIdleX = settings->value("idleX", false).toBool();
    savedIdleY = settings->value("idleY", false).toBool();
    settings->endGroup();

    savedSwX = absMemX;
    savedSwY = absMemY;
    anchorPendingX = pendingX && absMemValidX;
    anchorPendingY = pendingY && absMemValidY;
    // 非 pending 且有记忆坐标：启动首帧与记忆坐标比对，检测驱动器断电重启导致的多圈清零
    startupBaselineCheckX = absMemValidX && !anchorPendingX;
    startupBaselineCheckY = absMemValidY && !anchorPendingY;
    if (anchorPendingX || anchorPendingY) {
        qCInfo(lcBus) << "载入位置记忆(上次退出发过 0x80): X" << absMemX << "Y" << absMemY
                      << "mm, 连上后按第一帧位置读数重新对齐坐标";
    } else if (absMemValidX || absMemValidY) {
        qCInfo(lcBus) << "载入位置记忆: X" << (absMemValidX ? absMemX : 0.0)
                      << "Y" << (absMemValidY ? absMemY : 0.0)
                      << "mm 偏移 X" << posOffsetX << "Y" << posOffsetY
                      << "，启动后首帧将核对位置是否与记忆一致";
    }
}

// 断使能（Motor Off，0x80）：清除运行状态并断开电机输出，电机可自由手推。
// 0x81 只是减速停止，驱动器仍保持力矩，所以必须用 0x80。
// 走发送队列，保证与位置查询一问一答，避免和回包撞帧。
void ScanControlHuiChuan::releaseMotors()
{
    stopSettleActive = false;
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcBus) << "断使能失败: 网关未连接，电机仍保持使能。"
                            "意外掉线时程序无法发送，需在网关配置通讯超时自动断使能";
        return;
    }
    auto buildOff = [this](quint8 id) {
        QByteArray frame;
        frame.append(static_cast<char>(0x3E));      // 帧头
        frame.append(static_cast<char>(0x80));      // Motor Off：断使能
        frame.append(static_cast<char>(id));        // 电机ID
        frame.append(static_cast<char>(0x00));      // 数据长度
        frame.append(static_cast<char>(calculateChecksum(frame)));
        return frame;
    };
    qCInfo(lcBus) << "断使能: X/Y 发送 0x80 电机关闭，电机可手推";
    cancelZeroWait("断使能");
    enqueueFrame(buildOff(0x02));
    enqueueFrame(buildOff(0x01));
    motorOffX = true;
    motorOffY = true;
}

// 链路异常/退出时绕开队列直接写，尽最大努力在链路彻底断开前发出 0x80
void ScanControlHuiChuan::releaseMotorsDirect(const char* reason, bool waitForSend)
{
    stopSettleActive = false;
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcBus) << "断使能未送达(" << reason << "): 链路已断，电机仍保持使能";
        return;
    }
    auto buildOff = [this](quint8 id) {
        QByteArray frame;
        frame.append(static_cast<char>(0x3E));
        frame.append(static_cast<char>(0x80));
        frame.append(static_cast<char>(id));
        frame.append(static_cast<char>(0x00));
        frame.append(static_cast<char>(calculateChecksum(frame)));
        return frame;
    };
    const QByteArray data = buildOff(0x02) + buildOff(0x01);
    // 与队列路径一样：0x80 写入前先记住软件坐标，下一帧读数用来重建 offset
    rememberPositionBeforeOff(0x00);
    // 与队列路径共用同一套清理：丢掉尚未发出的运动指令，清空两轴目标/暂存/点动跟踪和设零等待，
    // 避免 0x80 之后调度器还把队列里的旧运动指令写出去。
    cancelZeroWait(reason);
    if (!txQueue.isEmpty()) {
        qCInfo(lcBus) << "断使能(" << reason << "): 丢弃队列中" << txQueue.size() << "条未发出的指令";
        txQueue.clear();
    }
    resetAxisMotionState(0x00, reason);
    ++motionCommandSeq;
    const qint64 written = tcpSocket->write(data);
    tcpSocket->flush();
    busIdle.restart();
    if (written != data.size()) {
        qCWarning(lcBus) << "断使能(" << reason << "): 写入不完整" << written << "/" << data.size()
                         << tcpSocket->errorString();
        return;
    }

    if (waitForSend) {
        // flush 只把数据交给内核；退出路径紧接着就会关闭 socket，
        // 不等内核真正发完，0x80 会随发送缓冲一起丢掉，电机保持使能。
        QElapsedTimer waitTimer;
        waitTimer.start();
        qint64 lastPending = -1;
        while (tcpSocket->state() == QAbstractSocket::ConnectedState
               && tcpSocket->bytesToWrite() > 0
               && waitTimer.elapsed() < 300) {
            const qint64 pending = tcpSocket->bytesToWrite();
            if (pending == lastPending)
                break;          // 等了一轮没有进展，别再空转
            lastPending = pending;
            const int left = int(300 - waitTimer.elapsed());
            if (left <= 0 || !tcpSocket->waitForBytesWritten(left))
                break;
        }
        if (tcpSocket->bytesToWrite() > 0) {
            qCWarning(lcBus) << "断使能(" << reason << "): 300ms 内仍有"
                             << tcpSocket->bytesToWrite() << "字节未发出"
                             << tcpSocket->errorString();
        }
    }

    motorOffX = true;
    motorOffY = true;
    sinceLastTxFrame.restart();
    sinceMotionCmd.invalidate();
    qCInfo(lcBus) << "断使能(" << reason << "): 0x80 已写入" << written << "字节"
                  << data.toHex(' ').toUpper();
}

void ScanControlHuiChuan::on_end(){

    qCInfo(lcBus) << "结束: X/Y 轴发送 0x81 停止";
    cancelZeroWait("结束扫查");
    // 停止命令优先：丢掉还没发出的运动指令，两条 0x81 插到队首，
    // 等当前在途的位置回包结束后立即发出，不与回包撞帧。
    if (!txQueue.isEmpty()) {
        qCInfo(lcBus) << "停止: 丢弃" << txQueue.size() << "条未发出的指令";
    }
    txQueue.clear();
    clearPendingMotions("结束扫查");
    const quint64 endSeq = motionCommandSeq;

    auto buildStop = [this](quint8 id) {
        QByteArray frame;
        frame.append(static_cast<char>(0x3E));      // 帧头
        frame.append(static_cast<char>(0x81));      // 命令
        frame.append(static_cast<char>(id));        // 电机ID
        frame.append(static_cast<char>(0x00));      // 数据长度
        frame.append(static_cast<char>(calculateChecksum(frame)));
        return frame;
    };
    enqueueFrame(buildStop(0x02), true);
    enqueueFrame(buildStop(0x01), true);

    // 0x81 之后驱动器仍保持使能，需要再补 0x80 松开电机。
    // 但 0x80 会清掉驱动器多圈计数，之后要用“断使能瞬间的软件坐标”重建 offset；
    // 如果按固定延时直接发，位置回包可能还停在运动/减速途中的旧值，
    // 用旧坐标对齐会让整个坐标系偏移(表现为回原 0 点不对、多走一段撞限位)。
    // 因此改为：等两轴都收到结束后的新位置回包且连续稳定后才发 0x80(见 checkStopSettle)。
    stopSettleActive = true;
    stopSettleEndSeq = endSeq;
    stopSettleElapsed.start();
    stopSettleStableSince.start();
    stopSettleSeqX = posUpdateSeqX;
    stopSettleSeqY = posUpdateSeqY;
    stopSettleRefX = lastXmm;
    stopSettleRefY = lastYmm;
    qCInfo(lcBus) << "结束: 已下发 0x81 停止，等待两轴位置停稳并收到新位置回包后再发送 0x80 断使能"
                  << "(当前 X=" << lastXmm << "mm Y=" << lastYmm << "mm"
                  << " X反馈" << (statX.sinceUpdate.isValid() ? statX.sinceUpdate.elapsed() : -1)
                  << "ms Y反馈" << (statY.sinceUpdate.isValid() ? statY.sinceUpdate.elapsed() : -1) << "ms)";
}

// 结束停机后的断使能前停稳确认：
// 必须看到两轴在结束之后都更新过位置，且连续 kStopSettleStableMs 位置变化 <= 0.05mm，
// 才发 0x80 断使能；超时仍未确认则保持电机使能并告警，避免用旧坐标重建 offset。
void ScanControlHuiChuan::checkStopSettle()
{
    if (!stopSettleActive)
        return;
    if (motionCommandSeq != stopSettleEndSeq) {
        stopSettleActive = false;
        qCInfo(lcBus) << "跳过延迟断使能: 结束后已有新的运动指令(如回原/开始)，避免中途断使能";
        return;
    }
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        stopSettleActive = false;
        qCWarning(lcBus) << "结束等待断使能取消: 网关已断开";
        return;
    }

    const qint64 xAge = (hasLastX && statX.sinceUpdate.isValid()) ? statX.sinceUpdate.elapsed() : -1;
    const qint64 yAge = (hasLastY && statY.sinceUpdate.isValid()) ? statY.sinceUpdate.elapsed() : -1;
    const bool xNew = posUpdateSeqX > stopSettleSeqX;
    const bool yNew = posUpdateSeqY > stopSettleSeqY;
    const bool fresh = xNew && yNew
            && xAge >= 0 && xAge <= kStopSettleFreshMs
            && yAge >= 0 && yAge <= kStopSettleFreshMs;
    if (!fresh) {
        // 还没拿到结束后的两轴新位置(或回包太旧)：重新开始稳定计时
        stopSettleStableSince.restart();
    } else if (qAbs(lastXmm - stopSettleRefX) > kStopSettleEpsMm
               || qAbs(lastYmm - stopSettleRefY) > kStopSettleEpsMm) {
        // 位置仍在变化(减速/滑行)：更新参考位置并重新计时
        stopSettleRefX = lastXmm;
        stopSettleRefY = lastYmm;
        stopSettleStableSince.restart();
    }

    if (fresh && stopSettleStableSince.elapsed() >= kStopSettleStableMs) {
        stopSettleActive = false;
        qCInfo(lcBus) << "结束停机后位置已停稳: X=" << lastXmm << "mm Y=" << lastYmm
                      << "mm, 连续" << stopSettleStableSince.elapsed() << "ms 无变化"
                      << "(共等待" << stopSettleElapsed.elapsed() << "ms)，发送 0x80 断使能";
        releaseMotors();
        return;
    }
    if (stopSettleElapsed.elapsed() >= kStopSettleTimeoutMs) {
        stopSettleActive = false;
        qCCritical(lcBus) << "结束停机后等待位置停稳超时" << kStopSettleTimeoutMs
                          << "ms：X=" << lastXmm << "mm Y=" << lastYmm
                          << "mm X反馈" << xAge << "ms Y反馈" << yAge << "ms"
                          << "；为避免用运动中的旧坐标重建坐标偏移，本次不发送 0x80，电机保持使能。"
                          << "请检查位置回包/网络后重新点击结束或手动断开";
    }
}
void ScanControlHuiChuan::on_backZero(){
    qCDebug(lcBus) << "回原: 由主界面下发 0xA4 位置指令，控制器 on_backZero 不处理";
}


void ScanControlHuiChuan::on_alarmReset(){

    auto buildClearError = [this](quint8 id) {
        QByteArray frame;
        frame.append(static_cast<char>(0x3E));      // 帧头
        frame.append(static_cast<char>(0x9B));      // 命令：清除电机错误标志
        frame.append(static_cast<char>(id));        // 电机ID
        frame.append(static_cast<char>(0x00));      // 数据长度
        frame.append(static_cast<char>(calculateChecksum(frame)));
        return frame;
    };
    if (!tcpSocket || tcpSocket->state() != QAbstractSocket::ConnectedState) {
        qCWarning(lcUi) << "点击 复位(清除报警) 被忽略: 网关未连接";
        return;
    }
    qCInfo(lcUi) << "点击 复位(清除报警): X/Y 轴发送 0x9B";
    enqueueFrame(buildClearError(0x02));
    enqueueFrame(buildClearError(0x01));
}
