// GatewayDiag — 网关 / RS485 透传链路独立诊断工具
//
// 用途：
//   在不启动 Locke 主程序的情况下，单独连接 192.168.4.1:8802，用只读指令
//   (0x92 读多圈角度、0x9A 读状态) 测试网关的 RS485 透传透明度、响应延迟、
//   网络/WiFi 状态，并把结果写到与主程序相同的 log 目录（单独文件
//   GatewayDiag_yyyyMMdd_HHmmss.log）。
//
// 安全：
//   本工具只发送 0x92 / 0x9A 两条只读查询指令，不会下发任何运动/停止/设零/断使能
//   指令，不会驱动电机。
//
// 用法：
//   GatewayDiag.exe [--host 192.168.4.1] [--port 8802]
//                   [--phase-sec 4] [--timeout-ms 300] [--idle-sec 2]
//                   [--wait] [--help]

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QNetworkInterface>
#include <QNetworkProxy>
#include <QProcess>
#include <QRegularExpression>
#include <QTcpSocket>
#include <QThread>
#include <cstdio>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <io.h>
#endif

// ---------------- 日志 ----------------
static QFile g_logFile;

static void outLine(const QString &text)
{
    const QString line = QString("[%1] %2")
            .arg(QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz"))
            .arg(text);
    const QByteArray utf8 = line.toUtf8();
    fwrite(utf8.constData(), 1, static_cast<size_t>(utf8.size()), stdout);
    fputc('\n', stdout);
    fflush(stdout);
    if (g_logFile.isOpen()) {
        g_logFile.write(utf8);
        g_logFile.write("\n");
        g_logFile.flush();
    }
}

static QString compactText(const QByteArray &raw, int maxLen = 1500)
{
    QString text = QString::fromUtf8(raw);
    if (text.contains(QChar(QChar::ReplacementCharacter)))
        text = QString::fromLocal8Bit(raw);
    QStringList lines;
    for (const QString &l : text.split(QLatin1Char('\n'))) {
        const QString t = l.trimmed();
        if (!t.isEmpty())
            lines << t;
    }
    return lines.join(QString::fromUtf8(" | ")).left(maxLen);
}

// ---------------- 指令帧 ----------------
static quint8 checksum8(const QByteArray &data)
{
    quint8 sum = 0;
    for (int i = 0; i < data.size(); ++i)
        sum = quint8(sum + quint8(data.at(i)));
    return sum;
}

static QByteArray buildReadFrame(quint8 cmd, quint8 axisId)
{
    QByteArray f;
    f.append(char(0x3E));
    f.append(char(cmd));
    f.append(char(axisId));
    f.append(char(0x00));
    f.append(char(checksum8(f)));
    return f;
}

// ---------------- 回复分类(0x92) ----------------
struct PositionVerdict {
    QString kind;       // L1 / L2 / L3 / tailValid / garbled / empty
    int foundAxis = 0;
    bool axisMatched = false;
    double mm = 0.0;
    QString detail;
};

static PositionVerdict classifyPositionReply(const QByteArray &buf, int expectedAxis)
{
    PositionVerdict v;
    const int n = buf.size();
    if (n == 0) {
        v.kind = QStringLiteral("empty");
        v.detail = QString::fromUtf8("无回包");
        return v;
    }
    const uint8_t *base = reinterpret_cast<const uint8_t *>(buf.constData());

    bool hasL2 = false, hasL3 = false;
    int l2Axis = 0, l3Axis = 0;
    double l2Mm = 0.0, l3Mm = 0.0;

    for (int i = 0; i < n; ++i) {
        // L1: 完整 14 字节 3E 92 ID 08 SUM <8B angle> <sum>
        if (i + 14 <= n) {
            const uint8_t *q = base + i;
            if (q[0] == 0x3E && q[1] == 0x92 && (q[2] == 1 || q[2] == 2) && q[3] == 0x08
                    && quint8(q[0] + q[1] + q[2] + q[3]) == q[4]) {
                uint8_t s = 0;
                for (int k = 0; k < 8; ++k) s = uint8_t(s + q[5 + k]);
                if (s == q[13]) {
                    int64_t a = 0;
                    for (int k = 0; k < 8; ++k) a |= (int64_t(q[5 + k]) << (8 * k));
                    v.kind = QStringLiteral("L1");
                    v.foundAxis = q[2];
                    v.axisMatched = (q[2] == expectedAxis);
                    v.mm = (double(a) * 0.01) / 60.0;
                    v.detail = QString::fromUtf8("完整14字节帧 axis=%1 mm=%2")
                            .arg(v.foundAxis).arg(v.mm, 0, 'f', 3);
                    return v;
                }
            }
        }
        // L2: 被吃掉 0x3E，13 字节 92 ID 08 SUM <8B angle> <sum>
        if (i + 13 <= n) {
            const uint8_t *q = base + i;
            if (q[0] == 0x92 && (q[1] == 1 || q[1] == 2) && q[2] == 0x08) {
                const uint8_t cs = quint8(0x3E + 0x92 + q[1] + 0x08);
                if (q[3] == cs) {
                    uint8_t s = 0;
                    for (int k = 0; k < 8; ++k) s = uint8_t(s + q[4 + k]);
                    if (s == q[12] && !hasL2) {
                        int64_t a = 0;
                        for (int k = 0; k < 8; ++k) a |= (int64_t(q[4 + k]) << (8 * k));
                        hasL2 = true;
                        l2Axis = q[1];
                        l2Mm = (double(a) * 0.01) / 60.0;
                    }
                }
            }
        }
        // L3: 只剩 08 DA/08 D9 锚点，11 字节 08 IDSUM <8B angle> <sum>
        if (i + 11 <= n) {
            const uint8_t *q = base + i;
            if (q[0] == 0x08 && (q[1] == 0xDA || q[1] == 0xD9)) {
                const uint8_t axis = (q[1] == 0xDA) ? 2 : 1;
                const uint8_t want = quint8(0x3E + 0x92 + axis + 0x08);
                if (q[1] == want) {
                    uint8_t s = 0;
                    for (int k = 0; k < 8; ++k) s = uint8_t(s + q[2 + k]);
                    if (s == q[10] && !hasL3) {
                        int64_t a = 0;
                        for (int k = 0; k < 8; ++k) a |= (int64_t(q[2 + k]) << (8 * k));
                        hasL3 = true;
                        l3Axis = axis;
                        l3Mm = (double(a) * 0.01) / 60.0;
                    }
                }
            }
        }
    }

    if (hasL2) {
        v.kind = QStringLiteral("L2");
        v.foundAxis = l2Axis;
        v.axisMatched = (l2Axis == expectedAxis);
        v.mm = l2Mm;
        v.detail = QString::fromUtf8("丢0x3E头轴%1 mm=%2").arg(l2Axis).arg(l2Mm, 0, 'f', 3);
        return v;
    }
    if (hasL3) {
        v.kind = QStringLiteral("L3");
        v.foundAxis = l3Axis;
        v.axisMatched = (l3Axis == expectedAxis);
        v.mm = l3Mm;
        v.detail = QString::fromUtf8("丢3字节头仅剩锚点轴%1 mm=%2").arg(l3Axis).arg(l3Mm, 0, 'f', 3);
        return v;
    }

    // 坏帧但尾部 8 字节角度 + 校验仍自洽：说明驱动器帧本身没问题，是传输中被改头
    if (n >= 9) {
        uint8_t s = 0;
        for (int k = 0; k < 8; ++k) s = uint8_t(s + base[n - 9 + k]);
        if (s == base[n - 1]) {
            v.kind = QStringLiteral("tailValid");
            v.detail = QString::fromUtf8("尾部角度+校验完好、仅帧头被改坏 (长度%1)").arg(n);
            return v;
        }
    }

    v.kind = QStringLiteral("garbled");
    v.detail = QString::fromUtf8("无法解析 (长度%1)").arg(n);
    return v;
}

// 0x9A 状态查询：完整应答 13 字节
// 3E 9A ID 07 SUMHEAD + 7 字节数据 + SUMDATA
static bool parseStatusReply(const QByteArray &buf, int expectedAxis)
{
    const int n = buf.size();
    const uint8_t *b = reinterpret_cast<const uint8_t *>(buf.constData());
    for (int i = 0; i + 13 <= n; ++i) {
        const uint8_t *q = b + i;
        if (q[0] == 0x3E && q[1] == 0x9A && q[2] == expectedAxis && q[3] == 0x07
                && quint8(q[0] + q[1] + q[2] + q[3]) == q[4]) {
            uint8_t s = 0;
            for (int k = 0; k < 7; ++k) s = uint8_t(s + q[5 + k]);
            if (s == q[12])
                return true;
        }
    }
    return false;
}

static QString hexOf(const QByteArray &b)
{
    return QString::fromLatin1(b.toHex(' ').toUpper());
}

// ---------------- 单次查询 ----------------
struct QueryOutcome {
    bool gotAny = false;
    qint64 latencyMs = -1;
    QByteArray bytes;
    bool disconnected = false;
};

static QueryOutcome queryOnce(QTcpSocket &sock, const QByteArray &tx,
                              int timeoutMs, int quietMs, QByteArray *leftover)
{
    QueryOutcome r;
    if (sock.bytesAvailable() > 0) {
        const QByteArray junk = sock.readAll();
        if (leftover)
            *leftover += junk;
    }
    sock.write(tx);
    sock.flush();
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        if (sock.bytesAvailable() > 0) {
            const QByteArray c = sock.readAll();
            if (!c.isEmpty()) {
                r.gotAny = true;
                r.latencyMs = t.elapsed();
                r.bytes = c;
                break;
            }
        }
        if (sock.state() != QAbstractSocket::ConnectedState) {
            r.disconnected = true;
            break;
        }
        const qint64 remain = timeoutMs - t.elapsed();
        if (remain <= 0)
            break;
        sock.waitForReadyRead(int(qMin<qint64>(remain, 20)));
    }
    if (r.gotAny) {
        QElapsedTimer quiet;
        quiet.start();
        while (quiet.elapsed() < quietMs) {
            if (sock.bytesAvailable() == 0) {
                if (sock.state() != QAbstractSocket::ConnectedState) {
                    r.disconnected = true;
                    break;
                }
                sock.waitForReadyRead(int(qMax<qint64>(1, quietMs - quiet.elapsed())));
            }
            const QByteArray c = sock.readAll();
            if (!c.isEmpty()) {
                r.bytes += c;
                quiet.restart();
            }
        }
    }
    return r;
}

// ---------------- 阶段统计 ----------------
struct PhaseResult {
    QString label;
    int rateHz = 0;
    int axisId = 0;
    int attempts = 0;
    int full = 0;
    int l2 = 0;
    int l3 = 0;
    int tailValid = 0;
    int garbled = 0;
    int empty = 0;
    int wrongAxis = 0;
    int echo = 0;
    int leftoverBytes = 0;
    int disc = 0;
    QList<qint64> lats;
    QStringList samples;

    double l1Pct() const { return attempts > 0 ? 100.0 * full / attempts : 0.0; }
};

static PhaseResult runPositionPhase(QTcpSocket &sock, int axisId, int rateHz,
                                    int phaseSec, int timeoutMs)
{
    PhaseResult r;
    r.axisId = axisId;
    r.rateHz = rateHz;
    r.label = QString::fromUtf8("%1Hz %2轴").arg(rateHz).arg(axisId == 2 ? QStringLiteral("X") : QStringLiteral("Y"));

    const QByteArray tx = buildReadFrame(0x92, quint8(axisId));
    const qint64 periodMs = qMax<qint64>(1, 1000 / rateHz);
    QElapsedTimer phase;
    phase.start();
    const qint64 totalMs = qint64(phaseSec) * 1000;

    while (phase.elapsed() < totalMs) {
        if (sock.state() != QAbstractSocket::ConnectedState) {
            ++r.disc;
            break;
        }
        const qint64 queryStart = phase.elapsed();
        QByteArray leftover;
        const QueryOutcome o = queryOnce(sock, tx, timeoutMs, 40, &leftover);
        r.leftoverBytes += leftover.size();
        ++r.attempts;
        if (o.latencyMs >= 0)
            r.lats.append(o.latencyMs);
        if (o.disconnected)
            ++r.disc;
        if (o.bytes.contains(tx))
            ++r.echo;
        const PositionVerdict v = classifyPositionReply(o.bytes, axisId);
        if (v.kind == QLatin1String("L1")) {
            ++r.full;
        } else if (v.kind == QLatin1String("L2")) {
            ++r.l2;
        } else if (v.kind == QLatin1String("L3")) {
            ++r.l3;
        } else if (v.kind == QLatin1String("tailValid")) {
            ++r.tailValid;
        } else if (v.kind == QLatin1String("garbled")) {
            ++r.garbled;
        } else {
            ++r.empty;
        }
        if (v.foundAxis != 0 && v.foundAxis != axisId)
            ++r.wrongAxis;
        if (v.kind != QLatin1String("L1") && v.kind != QLatin1String("empty")
                && r.samples.size() < 3) {
            r.samples << QString::fromUtf8("%1: %2").arg(v.detail).arg(hexOf(o.bytes));
        } else if (v.kind == QLatin1String("empty") && r.samples.size() < 3
                   && r.empty <= 3) {
            r.samples << QString::fromUtf8("无回包");
        }

        const qint64 now = phase.elapsed();
        const qint64 targetNext = queryStart + periodMs;
        if (targetNext > now)
            QThread::msleep(static_cast<unsigned long>(targetNext - now));
    }
    return r;
}

// ---------------- 环境信息 ----------------
static QByteArray runConsoleCommand(const QString &program, const QStringList &args, int timeoutMs)
{
    QProcess p;
    p.start(program, args);
    if (!p.waitForStarted(2000))
        return QByteArray();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(500);
    }
    return p.readAllStandardOutput() + p.readAllStandardError();
}

static void logSystemInfo(const QString &hostIP, int *pingAvgOut, int *pingLossOut)
{
    outLine(QString::fromUtf8("---------- 本机网卡 ----------"));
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
        outLine(QString::fromUtf8("网卡: %1 / %2 Up=%3 Running=%4 IPv4=%5")
                .arg(ni.humanReadableName()).arg(ni.name())
                .arg(up).arg(running).arg(ipv4s.join(QLatin1Char(','))));
    }

    outLine(QString::fromUtf8("---------- WiFi 状态 (netsh wlan show interfaces) ----------"));
    const QString wifi = compactText(runConsoleCommand(QStringLiteral("netsh"),
                                                       QStringList() << "wlan" << "show" << "interfaces", 5000));
    outLine(wifi.isEmpty() ? QString::fromUtf8("netsh 无输出") : QString::fromUtf8("WiFi: %1").arg(wifi));

    outLine(QString::fromUtf8("---------- ping 网关 %1 ----------").arg(hostIP));
    const QByteArray pingRaw = runConsoleCommand(QStringLiteral("ping"),
                                                 QStringList() << "-n" << "4" << "-w" << "1000" << hostIP, 8000);
    const QString pingText = compactText(pingRaw);
    outLine(pingText.isEmpty() ? QString::fromUtf8("ping 无输出") : QString::fromUtf8("ping: %1").arg(pingText));

    int avg = -1, loss = -1;
    QString decoded = QString::fromUtf8(pingRaw);
    if (decoded.contains(QChar(QChar::ReplacementCharacter)))
        decoded = QString::fromLocal8Bit(pingRaw);
    QRegularExpression reAvg(QString::fromUtf8("(?:Average|平均)\\s*=\\s*(\\d+)\\s*ms"),
                             QRegularExpression::CaseInsensitiveOption);
    const auto mAvg = reAvg.match(decoded);
    if (mAvg.hasMatch())
        avg = mAvg.captured(1).toInt();
    QRegularExpression reLoss(QString::fromUtf8("(\\d+)\\s*%\\s*(?:loss|丢失)"),
                              QRegularExpression::CaseInsensitiveOption);
    const auto mLoss = reLoss.match(decoded);
    if (mLoss.hasMatch())
        loss = mLoss.captured(1).toInt();
    if (pingAvgOut) *pingAvgOut = avg;
    if (pingLossOut) *pingLossOut = loss;
    outLine(QString::fromUtf8("ping 解析: 平均延迟=%1 ms 丢包=%2%")
            .arg(avg >= 0 ? QString::number(avg) : QString::fromUtf8("未知"))
            .arg(loss >= 0 ? QString::number(loss) : QString::fromUtf8("未知")));
}

// ---------------- 运行期附加检测 ----------------
static void logIdleNoise(QTcpSocket &sock, int idleMs)
{
    if (idleMs <= 0)
        return;
    QByteArray acc;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < idleMs) {
        if (sock.state() != QAbstractSocket::ConnectedState)
            break;
        const qint64 remain = idleMs - t.elapsed();
        if (remain <= 0)
            break;
        if (sock.waitForReadyRead(int(qMin<qint64>(remain, 100))))
            acc += sock.readAll();
    }
    if (acc.isEmpty()) {
        outLine(QString::fromUtf8("空闲监听 %1ms: 未收到任何主动数据（无心跳/注册包/主动上报）").arg(idleMs));
    } else {
        outLine(QString::fromUtf8("空闲监听 %1ms: 收到 %2 字节主动数据: %3")
                .arg(idleMs).arg(acc.size()).arg(hexOf(acc.left(64))));
    }
}

static void runStatusTest(QTcpSocket &sock, int axisId, int attempts, int timeoutMs, QString *summaryOut)
{
    int ok = 0, bad = 0, none = 0;
    QStringList samples;
    const QByteArray tx = buildReadFrame(0x9A, quint8(axisId));
    for (int k = 0; k < attempts; ++k) {
        if (sock.state() != QAbstractSocket::ConnectedState)
            break;
        const qint64 start = QDateTime::currentMSecsSinceEpoch();
        QByteArray leftover;
        const QueryOutcome o = queryOnce(sock, tx, timeoutMs, 40, &leftover);
        if (parseStatusReply(o.bytes, axisId)) {
            ++ok;
        } else if (o.bytes.isEmpty()) {
            ++none;
            if (samples.size() < 2) samples << QString::fromUtf8("无回包");
        } else {
            ++bad;
            if (samples.size() < 2) samples << hexOf(o.bytes);
        }
        const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - start;
        if (elapsed < 1000)
            QThread::msleep(static_cast<unsigned long>(1000 - elapsed));
    }
    const QString axis = (axisId == 2) ? QStringLiteral("X") : QStringLiteral("Y");
    outLine(QString::fromUtf8("0x9A 状态查询 %1轴(ID%2): 尝试%3 完整应答=%4 收到但损坏=%5 无回包=%6 样本: %7")
            .arg(axis).arg(axisId).arg(attempts).arg(ok).arg(bad).arg(none)
            .arg(samples.isEmpty() ? QString::fromUtf8("(无)") : samples.join(QString::fromUtf8(" ; "))));
    if (summaryOut)
        *summaryOut = QString::fromUtf8("%1轴 完整%2/损坏%3/无回包%4")
                .arg(axis).arg(ok).arg(bad).arg(none);
}

// ---------------- 主流程 ----------------
static void printUsage()
{
    outLine(QString::fromUtf8("用法: GatewayDiag.exe [--host 192.168.4.1] [--port 8802]"));
    outLine(QString::fromUtf8("                      [--phase-sec 4] [--timeout-ms 300] [--idle-sec 2]"));
    outLine(QString::fromUtf8("                      [--wait] [--help]"));
    outLine(QString::fromUtf8("说明: 只发送 0x92/0x9A 只读查询，不会驱动电机；测试 1/5/10Hz 轮询。"));
}

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

#ifdef Q_OS_WIN
    SetConsoleOutputCP(CP_UTF8);
#endif

    QString host = QStringLiteral("192.168.4.1");
    int port = 8802;
    int phaseSec = 4;
    int timeoutMs = 300;
    int idleSec = 2;
    bool waitAtEnd = false;

    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString &a = args.at(i);
        if (a == QLatin1String("--host") && i + 1 < args.size()) host = args.at(++i);
        else if (a == QLatin1String("--port") && i + 1 < args.size()) port = args.at(++i).toInt();
        else if (a == QLatin1String("--phase-sec") && i + 1 < args.size()) phaseSec = qMax(1, args.at(++i).toInt());
        else if (a == QLatin1String("--timeout-ms") && i + 1 < args.size()) timeoutMs = qMax(50, args.at(++i).toInt());
        else if (a == QLatin1String("--idle-sec") && i + 1 < args.size()) idleSec = qMax(0, args.at(++i).toInt());
        else if (a == QLatin1String("--wait")) waitAtEnd = true;
        else if (a == QLatin1String("--help") || a == QLatin1String("-h")) {
            printUsage();
            return 0;
        }
    }

    // 日志文件：与主程序相同的 log 目录，独立文件名
    const QString logDirPath = QCoreApplication::applicationDirPath() + QStringLiteral("/log");
    QDir().mkpath(logDirPath);
    const QString fileName = QStringLiteral("GatewayDiag_%1.log")
            .arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss"));
    g_logFile.setFileName(QDir(logDirPath).filePath(fileName));
    g_logFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text);

    outLine(QString::fromUtf8("==================== GatewayDiag 网关/485 透传诊断开始 ===================="));
    outLine(QString::fromUtf8("Qt %1 | 目标 %2:%3 | 参数 phase=%4s timeout=%5ms idle=%6s")
            .arg(QString::fromLatin1(qVersion())).arg(host).arg(port).arg(phaseSec).arg(timeoutMs).arg(idleSec));
    outLine(QString::fromUtf8("日志文件: %1").arg(g_logFile.fileName()));
    outLine(QString::fromUtf8("安全说明: 仅发送 0x92(读位置)/0x9A(读状态) 只读命令，不会驱动电机"));

    int pingAvg = -1, pingLoss = -1;
    logSystemInfo(host, &pingAvg, &pingLoss);

    // 1) TCP 连接
    outLine(QString::fromUtf8("---------- TCP 连接 ----------"));
    QTcpSocket sock;
    sock.setProxy(QNetworkProxy::NoProxy);
    QElapsedTimer connTimer;
    connTimer.start();
    sock.connectToHost(host, quint16(port));
    if (!sock.waitForConnected(3000)) {
        outLine(QString::fromUtf8("连接失败: %1:%2 error=%3 (%4)")
                .arg(host).arg(port).arg(int(sock.error())).arg(sock.errorString()));
        outLine(QString::fromUtf8("结论: 网关不可达，请检查网关供电/WiFi/IP 配置，再重新运行本工具"));
        outLine(QString::fromUtf8("==================== GatewayDiag 结束 ===================="));
        g_logFile.close();
        if (waitAtEnd) getchar();
        return 2;
    }
    sock.setSocketOption(QAbstractSocket::LowDelayOption, 1);
    outLine(QString::fromUtf8("TCP 已连接: 本地 %1:%2 -> 对端 %3:%4 用时 %5ms")
            .arg(sock.localAddress().toString()).arg(sock.localPort())
            .arg(sock.peerAddress().toString()).arg(sock.peerPort())
            .arg(connTimer.elapsed()));

    // 2) 空闲监听（心跳/注册包/主动上报）
    logIdleNoise(sock, idleSec * 1000);

    // 3) 0x92 位置查询：1 / 5 / 10 Hz 三个阶段，逐轴测试
    outLine(QString::fromUtf8("---------- 0x92 位置查询透传测试 (每阶段 %1 秒) ----------").arg(phaseSec));
    const QList<int> rates = QList<int>() << 1 << 5 << 10;
    QList<PhaseResult> results;
    const QList<int> axes = QList<int>() << 2 << 1;   // 必须存成命名变量：临时量+operator<<链会悬垂
    for (int rate : rates) {
        for (int axis : axes) {
            const PhaseResult r = runPositionPhase(sock, axis, rate, phaseSec, timeoutMs);
            results.append(r);
            double latMin = -1, latAvg = -1, latMax = -1;
            if (!r.lats.isEmpty()) {
                qint64 sum = 0;
                latMin = latMax = r.lats.first();
                for (qint64 v : r.lats) {
                    sum += v;
                    latMin = qMin(latMin, double(v));
                    latMax = qMax(latMax, double(v));
                }
                latAvg = double(sum) / r.lats.size();
            }
            auto latText = [&](double v) {
                return v < 0 ? QString::fromUtf8("无") : QString::number(v, 'f', 1);
            };
            outLine(QString::fromUtf8("[%1] 尝试=%2 完整L1=%3(%4%) 丢头L2=%5 L3=%6 尾部完好头坏=%7 乱码=%8 无回包=%9 非本轴=%10 回显=%11 查询前残留=%12字节 延迟min/avg/max=%13/%14/%15ms")
                    .arg(r.label).arg(r.attempts).arg(r.full).arg(r.l1Pct(), 0, 'f', 1)
                    .arg(r.l2).arg(r.l3).arg(r.tailValid).arg(r.garbled).arg(r.empty)
                    .arg(r.wrongAxis).arg(r.echo).arg(r.leftoverBytes)
                    .arg(latText(latMin)).arg(latText(latAvg)).arg(latText(latMax)));
            if (!r.samples.isEmpty())
                outLine(QString::fromUtf8("[%1] 坏帧样本: %2").arg(r.label).arg(r.samples.join(QString::fromUtf8(" ; "))));
        }
    }

    // 4) 0x9A 状态查询透传测试（每轴 3 次）
    outLine(QString::fromUtf8("---------- 0x9A 状态查询透传测试 ----------"));
    QString statusSumX, statusSumY;
    runStatusTest(sock, 2, 3, timeoutMs, &statusSumX);
    runStatusTest(sock, 1, 3, timeoutMs, &statusSumY);

    sock.disconnectFromHost();
    if (sock.state() != QAbstractSocket::UnconnectedState)
        sock.waitForDisconnected(500);

    // 5) 汇总与判断
    outLine(QString::fromUtf8("========== 汇总与排查建议 =========="));
    int totAtt = 0, totL1 = 0, totL2 = 0, totL3 = 0, totTail = 0, totGar = 0, totEmpty = 0, totEcho = 0;
    int axisAtt[3] = {0, 0, 0}, axisL1[3] = {0, 0, 0};
    QList<qint64> allLats;
    for (const PhaseResult &r : results) {
        totAtt += r.attempts;
        totL1 += r.full;
        totL2 += r.l2;
        totL3 += r.l3;
        totTail += r.tailValid;
        totGar += r.garbled;
        totEmpty += r.empty;
        totEcho += r.echo;
        if (r.axisId >= 1 && r.axisId <= 2) {
            axisAtt[r.axisId] += r.attempts;
            axisL1[r.axisId] += r.full;
        }
        allLats += r.lats;
    }
    const double l1Pct = totAtt > 0 ? 100.0 * totL1 / totAtt : 0.0;
    double avgLat = -1;
    if (!allLats.isEmpty()) {
        qint64 sum = 0;
        for (qint64 v : allLats) sum += v;
        avgLat = double(sum) / allLats.size();
    }
    const double xL1Pct = axisAtt[2] > 0 ? 100.0 * axisL1[2] / axisAtt[2] : 0.0;
    const double yL1Pct = axisAtt[1] > 0 ? 100.0 * axisL1[1] / axisAtt[1] : 0.0;

    outLine(QString::fromUtf8("0x92 总计: 尝试%1 完整L1=%2(%3%) L2=%4 L3=%5 尾部完好头坏=%6 乱码=%7 无回包=%8")
            .arg(totAtt).arg(totL1).arg(l1Pct, 0, 'f', 1)
            .arg(totL2).arg(totL3).arg(totTail).arg(totGar).arg(totEmpty));
    outLine(QString::fromUtf8("分轴: X轴完整L1=%1%  Y轴完整L1=%2%  平均查询延迟=%3ms  回显次数=%4")
            .arg(xL1Pct, 0, 'f', 1).arg(yL1Pct, 0, 'f', 1)
            .arg(avgLat >= 0 ? QString::number(avgLat, 'f', 1) : QString::fromUtf8("未知"))
            .arg(totEcho));
    outLine(QString::fromUtf8("0x9A 状态: %1 ; %2").arg(statusSumX).arg(statusSumY));

    if (totAtt > 0) {
        if (l1Pct >= 99.0) {
            outLine(QString::fromUtf8("判断: 透传正常，位置回包完整率 %1%（网关透明）").arg(l1Pct, 0, 'f', 1));
        } else {
            outLine(QString::fromUtf8("判断: 网关/485 透传异常！完整 14 字节帧仅 %1%，百分之 %2 的位置回包被改写/损坏。")
                    .arg(l1Pct, 0, 'f', 1).arg(100.0 - l1Pct, 0, 'f', 1));
            outLine(QString::fromUtf8("建议1: 检查网关工作模式：TCP Server + 透明传输，关闭 Modbus RTU 转换/协议模式/帧模式；"));
            outLine(QString::fromUtf8("       串口 8N1 且波特率与驱动器一致(默认 115200)；打包时间/串口缓冲设为 0；"));
            outLine(QString::fromUtf8("       关闭心跳包/注册包/固定字符串/本地回显/主动上报，保存后断电重启网关。"));
            outLine(QString::fromUtf8("建议2: 驱动器 0.25ms 内应答，若网关为自动收发 485 电路(靠 RC 延时切方向)，"));
            outLine(QString::fromUtf8("       会吞掉回包开头的 3E 92 ID 08 SUM。请换带硬件方向控制的网关/串口服务器，"));
            outLine(QString::fromUtf8("       或查询网关是否有 485 换向延时/打包延时参数可调；可降低波特率对比坏帧率是否变化。"));
            outLine(QString::fromUtf8("建议3: 总线两端各接一个 120Ω 终端电阻(驱动器板上 R 第4位拨码=120Ω)，"));
            outLine(QString::fromUtf8("       检查 A/B 压接、屏蔽单端接地、远离电机动力线；必要时用 USB-485 直连驱动器验证。"));
        }
        if (totGar + totTail > totL2 + totL3) {
            outLine(QString::fromUtf8("特征: 多数失败帧连降级解析也失败(乱码多)，检查 485 干扰/接地/终端电阻与网关模式；"));
        }
        if (qAbs(xL1Pct - yL1Pct) >= 10.0) {
            const QString worse = (xL1Pct < yL1Pct) ? QStringLiteral("X") : QStringLiteral("Y");
            outLine(QString::fromUtf8("差异: %1 轴完整率明显更低(X %2% / Y %3%)，重点查该轴驱动器这一路接线/终端电阻，或把两轴对调到网关不同端子看故障是否跟着走。")
                    .arg(worse).arg(xL1Pct, 0, 'f', 1).arg(yL1Pct, 0, 'f', 1));
        }
        if (pingAvg >= 0 && avgLat > pingAvg + 40.0) {
            outLine(QString::fromUtf8("延迟: ping 网关 %1ms，但位置查询平均 %2ms，网关串口转发/打包多出约 %3ms，打包时间很可能不是 0。")
                    .arg(pingAvg).arg(avgLat, 0, 'f', 1).arg(avgLat - pingAvg, 0, 'f', 1));
        }
        if (pingLoss > 0) {
            outLine(QString::fromUtf8("网络: ping 丢包 %1%，存在网络波动/WiFi 不稳。").arg(pingLoss));
        }
        if (totEcho > 0) {
            outLine(QString::fromUtf8("回显: 收到查询帧本身 %1 次，网关本地回显未关闭。").arg(totEcho));
        }
        // 轮询频率相关性
        double l1Low = -1, l1High = -1;
        for (const PhaseResult &r : results) {
            if (r.rateHz == 1) {
                l1Low = (l1Low < 0) ? r.l1Pct() : (l1Low + r.l1Pct()) / 2.0;
            } else if (r.rateHz == 10) {
                l1High = (l1High < 0) ? r.l1Pct() : (l1High + r.l1Pct()) / 2.0;
            }
        }
        if (!results.isEmpty() && l1Low >= 0 && l1High >= 0) {
            outLine(QString::fromUtf8("频率相关性: 1Hz 完整率≈%1%，10Hz 完整率≈%2%，%3。")
                    .arg(l1Low, 0, 'f', 1).arg(l1High, 0, 'f', 1)
                    .arg(qAbs(l1Low - l1High) >= 10.0
                         ? QString::fromUtf8("差异明显，坏帧与轮询频率/切换时序有关")
                         : QString::fromUtf8("基本一致，坏帧与轮询频率无关，属于链路固定改写/损坏")));
        }
    }

    outLine(QString::fromUtf8("==================== GatewayDiag 诊断结束 ===================="));
    outLine(QString::fromUtf8("日志已保存: %1").arg(g_logFile.fileName()));
    g_logFile.close();
    if (waitAtEnd) {
        outLine(QString::fromUtf8("按回车退出..."));
        getchar();
    }
    return 0;
}
