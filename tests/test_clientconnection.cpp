#include <QtTest/QtTest>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QNetworkProxy>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <memory>

#include "net/ClientConnection.h"
#include "net/ClipboardSync.h"
#include "net/FileReceiver.h"
#include "net/HostServer.h"
#include "net/Session.h"
#include "protocol/Clipboard.h"
#include "protocol/Cursor.h"
#include "protocol/FileChannel.h"
#include "protocol/FileTransfer.h"
#include "protocol/Frame.h"
#include "protocol/InputEvent.h"
#include "protocol/ScreenControl.h"
#include "protocol/ScreenCurtain.h"

namespace {

// v11：测试里的接收端也要像生产被控端那样回 FILE_RESULT，否则发送端
// （FileSender 进入 AwaitingResult）会一直等到 10 s 超时。
void wireResultReplies(lanrdp::FileReceiver *receiver)
{
    QObject::connect(receiver, &lanrdp::FileReceiver::resultReady, receiver,
                     [](lanrdp::FileReceiver::Source from, std::uint32_t transferId, bool ok,
                        const QString &reason) {
                         auto *session = const_cast<lanrdp::Session *>(
                             static_cast<const lanrdp::Session *>(from));
                         if (!session)
                             return;
                         lanrdp::FileResult result;
                         result.transferId = transferId;
                         result.ok         = ok;
                         result.reason     = reason;
                         session->sendFrame(
                             static_cast<std::uint8_t>(lanrdp::FrameType::FileResult),
                             lanrdp::encodeFileResult(result));
                     });
}

} // namespace

// ClientConnection 的**通用行为**测试。
//
// 与 `test_clientconnection_h264.cpp` 的分工：那个专测 H.264 收帧 / 解码 / 显示预算
// 那条媒体链路；本文件放与媒体无关的连接行为（代理、参数记录……）。
//
// 缘起（真机部署时暴露的 bug）：控制端连另一台机器报
// RESULT DENY The proxy type is invalid for this operation
// 而连 127.0.0.1 却一切正常。根因是 `QTcpSocket` 默认走**系统代理**（Windows 的
// Internet Settings / 环境变量 `*_proxy`），局域网 IP 不在代理的 bypass 名单里就被拦下。
// 一个纯局域网直连的工具不该受这个影响 —— 这条用例把它钉死。
class TestClientConnection : public QObject
{
    Q_OBJECT

private slots:
    void clientSocketBypassesSystemProxy();
    void transferIdsStartUnpredictablyAndIncrease();
    // 死链判定的**计时起点**（未握手时不能拿「从未收到」哨兵当静默时长）
    void deadLinkDetectionPicksClockByFirstByte();
    // 自动重连退避必须逐轮增长（不能在每轮 connectTo 里被清零）
    void reconnectBackoffGrowsAcrossAutoReconnects();
    // 自动重连不能无限重试：到上限就停下等用户点【重连】
    void autoReconnectStopsAfterMaxAttempts();
    // 口令被拒 ≠ 网络故障：不许自动重连（否则拿错口令无限重试 + 刷爆对端退避）
    void authRejectionStopsAutoReconnect();
    // 握手完成前被断开（旧版本对端静默断）不能报成「口令不对」
    void handshakeDropWithoutDenyIsNotReportedAsWrongPassword();
    // 退役 socket 的迟到错误不许结算到新一轮尝试上（否则新连接永远 ready 不了）
    void errorFromRetiredSocketIsNotCurrent();
    // 连着的时候再连一次：旧 socket 的临终 disconnected 不许拆掉新连接
    void reconnectingWhileConnectedKeepsNewSession();
    // 一批文件必须串行发（FileSender 同一时刻只能传一个，撞上去会中止前一个）
    void sendFilesQueuesOneFileAtATime();
    // 队列里有一份发不出去就整批放弃（对端按清单凑批，缺一个就永远等不齐）
    void failedFileAbandonsTheRestOfTheBatch();
    // 剪贴板里的一批文件：先清单、再文件，两者必须指向同一批
    void sendClipboardFilesSendsManifestThenFiles();
    // 0 字节文件跳过而不是整批放弃；清单也只剩真正要发的那批
    void emptyFilesAreSkippedWithoutAbandoningTheBatch();
    void clipboardBatchSkipsEmptyFilesAndKeepsManifestInSync();
    // 反向（被控端 → 控制端）：只有本端持着操作权时才把文件写到本机硬盘
    void fileFramesRequireTheInputToken();
    // 协议 v9：控制鉴权后自动建文件通道；文件只走文件通道，控制通道无文件帧
    void fileChannelOpensAutomaticallyAndCarriesFiles();
    // 文件通道断开不动控制连接与令牌；同一票据自动重连后能继续收发文件
    void fileChannelDisconnectKeepsControlAndReconnects();
    // 主动断开 / teardown：关闭文件通道且不再重连
    void teardownClosesFileChannelWithoutReconnect();
    // FILE_CANCEL 经文件通道到达：立刻清理磁盘上的半截文件
    void fileCancelOnFileChannelRemovesPartialFile();
    // 令牌申请被拒后进入冷却：期间按键不再反复重发 TokenReq
    void rejectedTokenRequestCoolsDown();
    // 令牌申请被拒给一行可见提示；持令牌被收回仍按「收回」提示
    void rejectedTokenRequestLogsRefusal();
    // 文本直送：未持令牌不发帧（只申请）、持令牌发 INPUT_TEXT、空串/超长本地拒绝
    void sendTextSendsInputText();
    // M-3：选屏与输入同门控（未持令牌只申请不发送）；请求未被采纳时明确报信号
    void selectScreenRequiresTokenAndReportsRejection();
    // 远端光标帧（v8）：合法帧转发为信号、坏载荷静默丢弃、断连发 cursorReset
    void cursorFramesEmitSignalsAndResetOnDisconnect();
    // v11：SCREEN_CURTAIN 状态帧 -> curtainChanged；坏载荷忽略；拆除连接补发 false
    void screenCurtainFrameEmitsSignalAndResetsOnTeardown();
};

// 传输 id 从随机值起步、同连接内递增。
//
// 病灶：固定从 1 开始 ⇒ 每条连接都用同一串 id（1,2,3,…）。接收侧改成按来源
// 隔离后已不再依赖「id 全局唯一」，但可预测的 id 仍是白送的便利（对端能拿它
// 构造「同 id 打断」）。随机起点把这点抹掉，且不改变协议（id 仍是 quint32）。
void TestClientConnection::transferIdsStartUnpredictablyAndIncrease()
{
    lanrdp::ClientConnection conn;

    const quint32 first = conn.nextTransferId();

    // 起点不该是那串「经典小整数」——真的随机取值撞上它们的概率极低。
    QVERIFY2(first != 1u, "传输 id 不该再从 1 起步");
    QVERIFY2(first > 1000u, "起点应当明显偏离小整数区间");

    // 同一连接内仍要递增（这是它唯一必须保证的性质）。
    // 通过反射式的重复采样做不到（id 只在 sendFile 时推进），
    // 故这里改为「多次新建连接，起点各不相同」来证明它确实随机。
    QSet<quint32> starts;
    for (int i = 0; i < 8; ++i) {
        lanrdp::ClientConnection c;
        starts.insert(c.nextTransferId());
    }
    QVERIFY2(starts.size() > 1, "不同连接的起点应当不同（否则还是固定值）");
}

void TestClientConnection::clientSocketBypassesSystemProxy()
{
    // 布置「机器上开着系统代理」的现场 —— 这正是真机连不上时那个环境。
    // 只在用例内改，末尾恢复，免得污染同进程里的其它用例。
    const QNetworkProxy saved = QNetworkProxy::applicationProxy();
    QNetworkProxy::setApplicationProxy(
        QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 9));

    lanrdp::ClientConnection conn;

    // 192.0.2.0/24 是 TEST-NET-2 保留段，不会真的连上 —— 本用例只关心 socket 的
    // 代理配置，不关心连接结果（连接失败是预期的，且由别的用例覆盖）。
    conn.connectTo(QStringLiteral("192.0.2.1"), 9000, QStringLiteral("pw"));

    QVERIFY2(conn.session(), "connectTo() 之后应当建好会话");
    QTcpSocket *sock = conn.session()->socket();
    QVERIFY2(sock, "会话应当持有 socket");

    // 核心断言：socket 必须被**显式**设成 NoProxy。
    //
    // 修复前这里是 `DefaultProxy` —— Qt 会转而解析 `applicationProxy()`（也就是上面
    // 那个 HTTP 代理），于是局域网 IP 直接被拦。这也是为什么「关了系统代理就好」。
    QCOMPARE(sock->proxy().type(), QNetworkProxy::NoProxy);

    conn.teardown();
    QNetworkProxy::setApplicationProxy(saved);
}

// 死链判定的计时起点分两种：收过字节 -> 从「最后一次收到」；一次都没收过
// （TCP 刚连上、握手响应还没回来）-> 从「本次尝试开始」。
//
// 病灶：只看 msSinceLastRx() 时，「从未收到」的哨兵（远大于任何阈值）恒为真，
// 于是刚建好的连接在**首个**心跳 tick（3 s）就被判死 —— 本该给满 10 s。
// 真机重连风暴里那 18 轮「3 秒收不到握手响应」就是它。
void TestClientConnection::deadLinkDetectionPicksClockByFirstByte()
{
    constexpr qint64 kNever = lanrdp::Session::kNeverReceivedMs;
    constexpr qint64 kDead  = 10000;

    // 一帧未收：以「本次尝试已过去多久」为钟
    QVERIFY2(!lanrdp::ClientConnection::isDeadLink(false, kNever, 3000, kDead),
             "刚连上 3 s、一帧未收，不该判死（哨兵不能当实际静默时长用）");
    QVERIFY2(!lanrdp::ClientConnection::isDeadLink(false, kNever, kDead, kDead),
             "恰好到阈值不算超时（判据是「超过」）");
    QVERIFY2(lanrdp::ClientConnection::isDeadLink(false, kNever, kDead + 1, kDead),
             "未握手且静默超过阈值，应当判死");

    // 收过字节：以「距上次收到」为钟（attemptElapsed 不再参与）
    QVERIFY2(!lanrdp::ClientConnection::isDeadLink(true, 5000, 999999, kDead),
             "最近收到过字节就不该判死，哪怕这次尝试已经很久");
    QVERIFY2(lanrdp::ClientConnection::isDeadLink(true, kDead + 1, 0, kDead),
             "收过字节但静默超过阈值，应当判死");
}

// 自动重连的退避必须**逐轮增长**（1 → 2 → 4… 倍基准，封顶）。
//
// 病灶：connectTo() 第一句曾是 cancelReconnect()，而它把 reconnectAttempt_ 清零；
// 自动重连又走 connectTo() ⇒ 每轮重连都把计数打回 0，退避恒为 1 倍基准
//（真机日志 24 行全是「1 秒后重连…（第 1 次）」，指数退避完全失效）。
void TestClientConnection::reconnectBackoffGrowsAcrossAutoReconnects()
{
    lanrdp::ClientConnection conn;
    conn.setReconnectBaseDelayMs(20);   // 压到毫秒级，别真等 1+2+4 秒

    // 「排一次重连」会打一条「…秒后重连…（第 N 次）」的日志 —— 用 N 观察退避计数。
    // ⚠️ 只取**排期**那条：紧接着的「正在重连…（第 N 次）」用的是同一个 N
    //（计数是排期时就自增的），两条都收会让序号看起来是 1,1,2,2,3,3…
    QStringList attempts;
    QStringList allLines;
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&attempts, &allLines](const QString &line) {
                         allLines << line;
                         if (!line.contains(QStringLiteral("后重连")))
                             return;
                         static const QRegularExpression re(QStringLiteral("（第 (\\d+) 次）"));
                         const auto m = re.match(line);
                         if (m.hasMatch())
                             attempts << m.captured(1);
                     });

    // 一个「连上就把对端踢掉」的服务端：让每次尝试都**在握手阶段失败**，从而
    // 稳定地排下一次重连。
    //
    // 不用「连一个没人监听的端口」：那种做法要让 connectToHost 靠 ConnectionRefused
    // 失败，实测在部分环境里第二次连接会卡在 ConnectingState（既不报错也不发
    // disconnected），重连链就断在那儿了 —— 那是环境噪声，不是被测行为。
    QTcpServer killer;
    QVERIFY(killer.listen(QHostAddress::LocalHost, 0));
    QObject::connect(&killer, &QTcpServer::newConnection, &killer, [&killer]() {
        while (killer.hasPendingConnections()) {
            QTcpSocket *s = killer.nextPendingConnection();
            s->abort();   // 直接掐断，不给握手响应
            s->deleteLater();
        }
    });

    conn.connectTo(QStringLiteral("127.0.0.1"), killer.serverPort(), QStringLiteral("pw"));

    // 基准 20 ms ⇒ 20 + 40 = 60 ms 就能攒到 3 次排期
    QElapsedTimer t;
    t.start();
    while (attempts.size() < 3 && t.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);

    QVERIFY2(attempts.size() >= 3,
             qPrintable(QStringLiteral("观测期内只排了 %1 次重连；日志：\n%2")
                            .arg(attempts.size())
                            .arg(allLines.join(QLatin1Char('\n')))));
    QCOMPARE(attempts.at(0), QStringLiteral("1"));
    QCOMPARE(attempts.at(1), QStringLiteral("2"));   // 旧实现恒为 "1" —— 这一条就是病灶
    QCOMPARE(attempts.at(2), QStringLiteral("3"));

    conn.disconnectNow();   // 收尾：停掉在途退避，别把定时器留给后续用例
    killer.close();
}

// 自动重连必须有上限：连续失败到顶就停下并提示用户，不能每 30 秒无休止地重试。
void TestClientConnection::autoReconnectStopsAfterMaxAttempts()
{
    lanrdp::ClientConnection conn;
    conn.setReconnectBaseDelayMs(5);
    conn.setMaxReconnectAttempts(3);
    QCOMPARE(conn.maxReconnectAttempts(), 3);

    QStringList lines;
    int         scheduled = 0;
    bool        stopped   = false;
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&lines, &scheduled, &stopped](const QString &line) {
                         lines << line;
                         if (line.contains(QStringLiteral("后重连")))
                             ++scheduled;
                         if (line.contains(QStringLiteral("自动重连已停止")))
                             stopped = true;
                     });

    QTcpServer killer;
    QVERIFY(killer.listen(QHostAddress::LocalHost, 0));
    QObject::connect(&killer, &QTcpServer::newConnection, &killer, [&killer]() {
        while (killer.hasPendingConnections()) {
            QTcpSocket *s = killer.nextPendingConnection();
            s->abort();
            s->deleteLater();
        }
    });

    conn.connectTo(QStringLiteral("127.0.0.1"), killer.serverPort(), QStringLiteral("pw"));

    QElapsedTimer t;
    t.start();
    while (!stopped && t.elapsed() < 1500)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);

    QVERIFY2(stopped, qPrintable(QStringLiteral("重连到上限后应当停下；日志：\n%1")
                                     .arg(lines.join(QLatin1Char('\n')))));
    QCOMPARE(scheduled, 3);
    QVERIFY2(!conn.reconnectPending(), "停下之后不该还留着退避定时器");

    // 停下之后给足时间：不能再偷偷排第 4 次
    t.restart();
    while (t.elapsed() < 200)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QCOMPARE(scheduled, 3);

    conn.disconnectNow();
    killer.close();
}

// 口令被拒 ≠ 网络故障：**不许**自动重连。
//
// 病灶：`AuthClient::failed` 只结算了握手状态，没把「被拒」这件事告诉重连判定，
// 于是对端一断 socket 就照常排退避 —— 每 30 s 拿同一个错口令再撞一次，永远失败；
// 同时被控端每轮都记一笔失败退避，那个来源 IP 的退避桶永远等不到清零。
//
// 判据用真实被控端 + 错口令走完整握手，而不是伪造 `AuthClient::failed` ——
// 要守的正是「拒绝之后 socket 断开这条真实时序」。
void TestClientConnection::authRejectionStopsAutoReconnect()
{
    lanrdp::HostServer host(QStringLiteral("right-password"));
    // 本用例只关心「被拒之后不重连」。失败退避会把同一来源的第二次尝试直接挡掉，
    // 那会把「标记有没有清掉」和「退避有没有过期」两件事混在一起 —— 关掉它。
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);

    QString listenError;
    QObject::connect(&host, &lanrdp::HostServer::listenFailed, &host,
                     [&listenError](quint16, const QString &reason) { listenError = reason; });
    QVERIFY2(host.listen(0, QHostAddress::LocalHost),
             qPrintable(QStringLiteral("被控端应当能在随机端口上监听：%1").arg(listenError)));

    lanrdp::ClientConnection conn;
    conn.setReconnectBaseDelayMs(20);   // 万一真排了重连，20 ms 内就能看到

    bool denied = false;
    QObject::connect(&conn, &lanrdp::ClientConnection::handshakeFinished, &conn,
                     [&denied](bool ok, const QString &message) {
                         if (!ok && message == QStringLiteral("denied"))
                             denied = true;
                     });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("wrong-password"));

    QElapsedTimer t;
    t.start();
    while (!denied && t.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QVERIFY2(denied, "错误口令应当以 denied 结算握手");

    // 拒绝之后再给足时间：旧行为下这窗口内必然排出（甚至跑完）好几轮重连。
    t.restart();
    while (t.elapsed() < 300)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);

    QVERIFY2(!conn.reconnectPending(),
             "口令被拒后不该排自动重连 —— 否则就是拿同一个错口令无限重试");

    // 用户改好口令后必须还能连：新的一次连接尝试要把「被拒」标记清掉。
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("right-password"));
    t.restart();
    while (!conn.ready() && t.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QVERIFY2(conn.ready(), "改对的口令应当能连上（被拒标记必须在新尝试时清掉）");

    conn.disconnectNow();
}

// 握手完成前被断开 ≠ 口令不对。
//
// 旧版本被控端（如 v9）收到版本不符的首帧会直接断开、不发 HANDSHAKE_DENY；
// 这一路径走的是 AuthClient 的 disconnected 分支，与「收到 DENY」同形。
// 提示必须区分：否则用户看到「口令不正确」会去反复核对口令，真正原因是两端版本不一致。
void TestClientConnection::handshakeDropWithoutDenyIsNotReportedAsWrongPassword()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    bool sawDrop = false;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&]() {
        while (QTcpSocket *s = server.nextPendingConnection()) {
            // 模拟旧版本被控端：一连上就发 v9 的 HANDSHAKE_CHALLENGE（32 B nonce）。
            // 真实 v9 旧端正是这样：AuthServer::attach 立刻先发挑战；新客户端
            // Session 解析到版本号不符 → 自己 disconnectFromHost → AuthClient
            // 走 Session::disconnected 分支（不是 socket 的 RemoteHostClosed 错误分支）。
            QByteArray bad;
            bad.append(static_cast<char>(0x4C));
            bad.append(static_cast<char>(0x52));
            bad.append(static_cast<char>(9));   // 旧协议版本
            bad.append(static_cast<char>(15));  // HandshakeChallenge
            bad.append(static_cast<char>(32));  // payload len LE = 32
            bad.append(QByteArray(3, '\0'));
            bad.append(QByteArray(32, '\0'));
            s->write(bad);
            s->flush();
            sawDrop = true;
        }
    });

    lanrdp::ClientConnection conn;
    conn.setReconnectBaseDelayMs(20);  // 若误判成网络故障，20 ms 内就会排重连

    bool finished = false;
    QString message;
    QString status;
    QStringList logs;
    QObject::connect(&conn, &lanrdp::ClientConnection::handshakeFinished, &conn,
                     [&](bool ok, const QString &msg) {
                         if (!ok) {
                             finished = true;
                             message = msg;
                         }
                     });
    QObject::connect(&conn, &lanrdp::ClientConnection::statusMessage, &conn,
                     [&](const QString &text) { status = text; });
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&](const QString &line) { logs << line; });

    conn.connectTo(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("whatever"));

    QTRY_VERIFY_WITH_TIMEOUT(finished, 3000);
    QVERIFY(sawDrop);
    QVERIFY2(message == QStringLiteral("disconnected"),
             qPrintable(QStringLiteral("实际：%1；日志：%2").arg(message, logs.join(QStringLiteral(" | ")))));
    QVERIFY2(status.contains(QStringLiteral("版本")),
             qPrintable(QStringLiteral("握手前断开应提示版本可能不一致，实际：") + status));
    QVERIFY2(!status.contains(QStringLiteral("口令")),
             qPrintable(QStringLiteral("未收到 DENY 不该报口令错误，实际：") + status));

    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 150)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QVERIFY2(!conn.reconnectPending(), "握手前断开不应自动重连");
}

// 退役 socket 的迟到错误不能被当成「当前连接」的错误。
//
// 病灶：错误分支读的是 session_->socket()，且会把 handshakeReported_ 置位。
// teardown() 之后旧 socket 并没有立刻消失（Session 走 deleteLater），它若在新一轮
// connectTo() 之后才报错，就会把新连接结算成失败 —— 之后真握手回来会被
// handshakeReported_ 挡在门外，ready 永远是 false，画面不来。
//
// 只钉判据本身：真实时序（旧 socket 恰好在重建之后的一个事件循环回合内报错）
// 没法在不给本类开测试钩子的前提下稳定复现，硬造一条就是不可靠用例。
void TestClientConnection::errorFromRetiredSocketIsNotCurrent()
{
    auto *current = new QTcpSocket;   // 所有权随即交给 Session
    auto *retired = new QTcpSocket;   // 模拟上一轮退役、尚未被 deleteLater 回收的 socket
    lanrdp::Session session(current, nullptr);

    QVERIFY2(lanrdp::ClientConnection::isCurrentSocket(&session, current),
             "当前会话持有的 socket 必须被判为当前 socket");
    QVERIFY2(!lanrdp::ClientConnection::isCurrentSocket(&session, retired),
             "退役 socket 的迟到错误不该结算到当前连接上");
    QVERIFY2(!lanrdp::ClientConnection::isCurrentSocket(nullptr, current),
             "会话已拆除时没有「当前 socket」，任何错误都不该结算");

    delete retired;   // current 随 session 析构回收
}

// 连着的时候再连一次（点【重连】、或对同一格重复发起连接）：新连接必须活下来。
//
// 病灶：socket 的 disconnected 处理没判归属。teardown() 把旧 Session 交给
// deleteLater，旧 socket 那一刻**仍连着**；下一轮事件循环回收它时，QTcpSocket
// 的析构会**同步**发 disconnected ⇒ onSocketDisconnected() 把 teardown() 刚建好
// 的新会话一并拆掉。界面上的表现就是「重连后画面一闪就断」。
//
// 判据用两条：新连接要真的就绪（关掉自动重连，否则重连兜底会把症状盖掉），
// 以及全程不许出现 connectionLost —— 这是我们主动换连接，不是「断了」。
void TestClientConnection::reconnectingWhileConnectedKeepsNewSession()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    QVERIFY2(host.listen(0, QHostAddress::LocalHost), "被控端应当能在随机端口上监听");

    lanrdp::ClientConnection conn;
    conn.setAutoReconnectEnabled(false);

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));

    QElapsedTimer t;
    t.start();
    while (!conn.ready() && t.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QVERIFY2(conn.ready(), "首次连接应当能建立");

    int lostCount = 0;
    QObject::connect(&conn, &lanrdp::ClientConnection::connectionLost, &conn,
                     [&lostCount]() { ++lostCount; });

    // 第二次连接：此刻旧 socket 还没被回收，仍在 ConnectedState。
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));

    // 强制处理 DeferredDelete —— processEvents() 不做这一步，而「旧 socket 析构」
    // 正是旧实现里新连接被拆的那一刻。
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

    QVERIFY2(conn.session() != nullptr, "重连之后必须持有新的会话（旧会话的析构不许清空它）");

    t.restart();
    while (!conn.ready() && t.elapsed() < 5000)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    QVERIFY2(conn.ready(), "重连之后新连接应当照常就绪");
    QCOMPARE(lostCount, 0);   // 旧实现这里为 1

    conn.disconnectNow();
}

// 一次交出去三个文件，必须是「一个传完再传下一个」。
//
// FileSender 的 start() 在状态仍是 Sending 时会先 conclude(false) 把前一个中止掉，
// 所以从前连着调三次 sendFile 只会送达最后一个（前两个各留一条「已中止」日志、
// 接收侧半截文件被删）。剪贴板复制文件正好是「一次三个」，必须走队列。
void TestClientConnection::sendFilesQueuesOneFileAtATime()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    // 接收侧用真的 FileReceiver（生产拓扑：一个实例、按来源分别记账）
    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(path);
                     });
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver](lanrdp::Session *file, lanrdp::Session *) {
                         QObject::connect(file, &lanrdp::Session::frameReceived,
                                          receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    QStringList started;
    QObject::connect(&conn, &lanrdp::ClientConnection::fileStarted, &conn,
                     [&started](const QString &name, quint64) { started.append(name); });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QVERIFY2(conn.ready(), "应当能连上测试用被控端");
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);

    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    QStringList paths;
    for (const char *name : {"a.txt", "b.txt", "c.txt"}) {
        const QString path = QDir(sendDir.path()).absoluteFilePath(QLatin1String(name));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArrayLiteral("payload-") + name);
        file.close();
        paths.append(path);
    }

    QVERIFY(conn.sendFiles(paths));
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 3, 15000);

    // 顺序 = 提交顺序：串行发送的唯一可观测证据
    QStringList landedNames;
    for (const QString &path : landed)
        landedNames.append(QFileInfo(path).fileName());
    QCOMPARE(landedNames,
             (QStringList{QStringLiteral("a.txt"), QStringLiteral("b.txt"),
                          QStringLiteral("c.txt")}));
    QCOMPARE(started, landedNames);

    conn.disconnectNow();
}

// 队列里有一份发不出去就整批放弃，不接受「能发几个发几个」。
//
// 剪贴板这批是对端按清单**凑齐**才写进剪贴板的：少一个就永远凑不齐，
// 已经落盘的几个只能在超时后连同清单一起作废（对方白白多收文件）。
// 所以 start() 一失败就清队列、别再往下发。
void TestClientConnection::failedFileAbandonsTheRestOfTheBatch()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(QFileInfo(path).fileName());
                     });
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver](lanrdp::Session *file, lanrdp::Session *) {
                         QObject::connect(file, &lanrdp::Session::frameReceived,
                                          receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    QStringList started;
    QStringList logs;
    QObject::connect(&conn, &lanrdp::ClientConnection::fileStarted, &conn,
                     [&started](const QString &name, quint64) { started.append(name); });
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&logs](const QString &message) { logs.append(message); });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QVERIFY2(conn.ready(), "应当能连上测试用被控端");
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);

    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    auto createFile = [&sendDir](const QString &name) {
        const QString path = QDir(sendDir.path()).absoluteFilePath(name);
        QFile         file(path);
        if (!file.open(QIODevice::WriteOnly))
            return QString();
        file.write(QByteArrayLiteral("payload-") + name.toUtf8());
        return path;
    };
    const QString first = createFile(QStringLiteral("a.txt"));
    const QString third = createFile(QStringLiteral("c.txt"));
    QVERIFY(!first.isEmpty());
    QVERIFY(!third.isEmpty());

    // 中间那个不存在 ⇒ start() 立即失败（空文件同理）
    const QString missing = QDir(sendDir.path()).absoluteFilePath(QStringLiteral("missing.txt"));
    QVERIFY(!QFileInfo::exists(missing));

    QVERIFY(conn.sendFiles(QStringList{first, missing, third}));

    // 先等接收侧真的落了第一份 —— 发送端的 finished 早于对端写盘，
    // 只等日志会在接收侧还没处理完时就断言（实测 landed 仍是 0）。
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(
        !logs.filter(QStringLiteral("已放弃队列中剩余的")).isEmpty(), 5000);
    QVERIFY2(logs.filter(QStringLiteral("已放弃队列中剩余的 1 个文件")).size() == 1,
             qPrintable(logs.join(QLatin1Char('\n'))));

    // 第一份照常送达；第三份一次都不该被发出（连 fileStarted 都不该有）
    QCOMPARE(landed, QStringList{QStringLiteral("a.txt")});
    QCOMPARE(started, QStringList{QStringLiteral("a.txt")});

    // 再等一拍，确认没有「悄悄补发」
    QTest::qWait(300);
    QCOMPARE(landed, QStringList{QStringLiteral("a.txt")});

    conn.disconnectNow();
}

// 剪贴板里的一批文件：**清单先走、文件随后**，而且清单里的名字与真正落盘的那批一致。
// 清单早一个、晚一个，接收侧就会一直等那几个不来的文件（最后整批放弃）。
void TestClientConnection::sendClipboardFilesSendsManifestThenFiles()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(path);
                     });

    // 接收侧的剪贴板同步器（不装端口：本用例只关心它认出清单这件事）
    auto clipboard = std::make_unique<lanrdp::ClipboardSync>();
    QStringList manifestNames;
    bool        manifestCameFirst = false;
    QObject::connect(clipboard.get(), &lanrdp::ClipboardSync::filesIncoming, clipboard.get(),
                     [&manifestNames, &manifestCameFirst, &landed](const QStringList &names) {
                         manifestNames    = names;
                         manifestCameFirst = landed.isEmpty();   // 清单必须先于文件
                     });

    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver, &clipboard](lanrdp::Session *file, lanrdp::Session *) {
                         QObject::connect(file, &lanrdp::Session::frameReceived, receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                         QObject::connect(file, &lanrdp::Session::frameReceived, clipboard.get(),
                                          [&clipboard](const lanrdp::Frame &frame) {
                                              clipboard->handleFrame(frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    QStringList logs;
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&logs](const QString &line) { logs.append(line); });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QVERIFY2(conn.ready(), "应当能连上测试用被控端");
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);

    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    QStringList paths;
    for (const char *name : {"甲.txt", "乙.txt"}) {
        // 源码是 UTF-8，字面量按 UTF-8 还原（QLatin1String 会把字节当 Latin-1 读坏）
        const QString path = QDir(sendDir.path()).absoluteFilePath(QString::fromUtf8(name));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArrayLiteral("payload-") + name);
        file.close();
        paths.append(path);
    }

    QVERIFY(conn.sendClipboardFiles(paths));
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 2, 15000);

    QCOMPARE(manifestNames, (QStringList{QStringLiteral("甲.txt"), QStringLiteral("乙.txt")}));
    QVERIFY2(manifestCameFirst, "清单必须先到：接收侧靠它决定「凑几个才写剪贴板」");

    // 超过上限：一个都不发，而且原因要落到日志里（按钮没反应总得有个说法）
    QStringList tooMany;
    for (int i = 0; i < lanrdp::kClipboardMaxFiles + 1; ++i)
        tooMany.append(QDir(sendDir.path()).absoluteFilePath(QStringLiteral("x%1.txt").arg(i)));
    QVERIFY(!conn.sendClipboardFiles(tooMany));
    QVERIFY2(!logs.isEmpty() && logs.last().contains(QStringLiteral("64")),
             qPrintable(logs.isEmpty() ? QStringLiteral("没有日志") : logs.last()));

    conn.disconnectNow();
}

// 0 字节文件：协议里 FILE_HEADER 拒收 totalSize == 0，所以队列直接把它滤掉，
// 其余文件照常发送 —— 不能让它一份失败把整批带走（资源管理器里选一批文件时
// 空文件很常见：.gitkeep / 空 txt / 锁文件）。
void TestClientConnection::emptyFilesAreSkippedWithoutAbandoningTheBatch()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(QFileInfo(path).fileName());
                     });
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver](lanrdp::Session *file, lanrdp::Session *) {
                         QObject::connect(file, &lanrdp::Session::frameReceived,
                                          receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    QStringList started;
    QStringList logs;
    QStringList statuses;
    QObject::connect(&conn, &lanrdp::ClientConnection::fileStarted, &conn,
                     [&started](const QString &name, quint64) { started.append(name); });
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&logs](const QString &message) { logs.append(message); });
    QObject::connect(&conn, &lanrdp::ClientConnection::statusMessage, &conn,
                     [&statuses](const QString &text) { statuses.append(text); });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QVERIFY2(conn.ready(), "应当能连上测试用被控端");
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);

    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    auto createFile = [&sendDir](const QString &name, const QByteArray &body) {
        const QString path = QDir(sendDir.path()).absoluteFilePath(name);
        QFile         file(path);
        if (!file.open(QIODevice::WriteOnly))
            return QString();
        file.write(body);
        return path;
    };
    const QString first = createFile(QStringLiteral("a.txt"), QByteArrayLiteral("alpha"));
    const QString empty = createFile(QStringLiteral("empty.txt"), QByteArray());
    const QString third = createFile(QStringLiteral("c.txt"), QByteArrayLiteral("gamma"));
    QVERIFY(!first.isEmpty());
    QVERIFY(!empty.isEmpty());
    QVERIFY(!third.isEmpty());
    QCOMPARE(QFileInfo(empty).size(), qint64(0));

    QVERIFY(conn.sendFiles(QStringList{first, empty, third}));
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 2, 15000);
    QCOMPARE(landed, (QStringList{QStringLiteral("a.txt"), QStringLiteral("c.txt")}));
    QCOMPARE(started, (QStringList{QStringLiteral("a.txt"), QStringLiteral("c.txt")}));
    QVERIFY2(logs.filter(QStringLiteral("已放弃队列中剩余的")).isEmpty(),
             qPrintable(logs.join(QLatin1Char('\n'))));
    QVERIFY2(!logs.filter(QStringLiteral("已跳过 1 个空文件")).isEmpty(),
             qPrintable(logs.join(QLatin1Char('\n'))));
    QVERIFY2(!statuses.filter(QStringLiteral("已跳过 1 个空文件")).isEmpty(),
             qPrintable(statuses.join(QLatin1Char('\n'))));

    // 只挑了一个空文件：一个都不发，而且状态栏要说清原因（不能静默失败）
    QVERIFY2(!conn.sendFile(empty), "只挑了空文件时不应启动发送");
    QVERIFY2(!statuses.isEmpty() && statuses.last().contains(QStringLiteral("空文件")),
             qPrintable(statuses.join(QLatin1Char('\n'))));

    QTest::qWait(200);
    QCOMPARE(landed, (QStringList{QStringLiteral("a.txt"), QStringLiteral("c.txt")}));

    conn.disconnectNow();
}

// 剪贴板这批含空文件：清单与文件必须是同一批（都只剩非空的那些）。
// 如果清单带上空文件而文件不发，对端会一直等它直到凑批超时，整批作废。
void TestClientConnection::clipboardBatchSkipsEmptyFilesAndKeepsManifestInSync()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(QFileInfo(path).fileName());
                     });

    auto clipboard = std::make_unique<lanrdp::ClipboardSync>();
    QStringList manifestCalls;
    QObject::connect(clipboard.get(), &lanrdp::ClipboardSync::filesIncoming, clipboard.get(),
                     [&manifestCalls](const QStringList &names) { manifestCalls.append(names.join(',')); });

    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver, &clipboard](lanrdp::Session *file, lanrdp::Session *) {
                         QObject::connect(file, &lanrdp::Session::frameReceived, receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                         QObject::connect(file, &lanrdp::Session::frameReceived, clipboard.get(),
                                          [&clipboard](const lanrdp::Frame &frame) {
                                              clipboard->handleFrame(frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    QStringList logs;
    QStringList statuses;
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&logs](const QString &line) { logs.append(line); });
    QObject::connect(&conn, &lanrdp::ClientConnection::statusMessage, &conn,
                     [&statuses](const QString &line) { statuses.append(line); });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);

    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    auto createFile = [&sendDir](const QString &name, const QByteArray &body) {
        const QString path = QDir(sendDir.path()).absoluteFilePath(name);
        QFile         file(path);
        if (!file.open(QIODevice::WriteOnly))
            return QString();
        file.write(body);
        return path;
    };
    const QString a    = createFile(QStringLiteral("甲.txt"), QByteArrayLiteral("payload-a"));
    const QString zero = createFile(QStringLiteral("空.txt"), QByteArray());
    const QString b    = createFile(QStringLiteral("乙.txt"), QByteArrayLiteral("payload-b"));
    QVERIFY(!a.isEmpty() && !zero.isEmpty() && !b.isEmpty());

    QVERIFY(conn.sendClipboardFiles(QStringList{a, zero, b}));
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 2, 15000);
    QCOMPARE(landed, (QStringList{QStringLiteral("甲.txt"), QStringLiteral("乙.txt")}));
    QCOMPARE(manifestCalls, (QStringList{QStringLiteral("甲.txt,乙.txt")}));
    QVERIFY2(!logs.filter(QStringLiteral("已跳过 1 个空文件")).isEmpty(),
             qPrintable(logs.join(QLatin1Char('\n'))));

    // 整批都是空文件：不发明细、不发文件，并说清为什么（不能发一个空清单让对端干等）
    QVERIFY2(!conn.sendClipboardFiles(QStringList{zero}), "全为空文件不应启动发送");
    QVERIFY2(!logs.filter(QStringLiteral("都是空文件")).isEmpty(),
             qPrintable(logs.join(QLatin1Char('\n'))));
    QTest::qWait(200);
    QCOMPARE(manifestCalls.size(), 1);
    QCOMPARE(landed.size(), 2);

    conn.disconnectNow();
}

// 反向传文件（被控端 → 控制端）：本端必须**持着操作权**才收。
//
// 门放在 ClientConnection 而不是只放在发送端：对端可以被换成任何东西，
// 接收端自己守才算数。正常情况下两道门同开同闭（被控端也只在有人持令牌时发），
// 所以这里造的正是「门不一样」的那一刻。
void TestClientConnection::fileFramesRequireTheInputToken()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer = nullptr;
    lanrdp::Session *filePeer = nullptr;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer](lanrdp::Session *session) { peer = session; });
    // v9 起文件帧只走文件通道（第二条连接），所以「反向传文件」要发到那上面
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&filePeer](lanrdp::Session *file, lanrdp::Session *) { filePeer = file; });

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    lanrdp::ClientConnection conn;
    conn.setReceiveDir(recvDir.path());
    QStringList landed;
    QObject::connect(&conn, &lanrdp::ClientConnection::fileReceived, &conn,
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(path);
                     });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    QTRY_VERIFY(filePeer != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QVERIFY2(!conn.hasToken(), "被控端没发令牌时本端不该自认为持有操作权");

    // 一小份完整的文件（HEADER + 一块 CHUNK + END），够走完落盘与 sha 校验。
    const QByteArray body = QByteArrayLiteral("reverse-direction-payload");
    const auto sendWholeFile = [&body](lanrdp::Session *s, const QString &name) {
        lanrdp::FileHeader header;
        header.transferId = 42;
        header.name       = name;
        header.totalSize  = quint64(body.size());
        s->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::FileHeader),
                     lanrdp::encodeFileHeader(header));

        lanrdp::FileChunk chunk;
        chunk.transferId = 42;
        chunk.offset     = 0;
        chunk.data       = body;
        s->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::FileChunk),
                     lanrdp::encodeFileChunk(chunk));

        lanrdp::FileEnd end;
        end.transferId = 42;
        end.bytesSent  = quint64(body.size());
        end.sha256     = QCryptographicHash::hash(body, QCryptographicHash::Sha256);
        s->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::FileEnd),
                     lanrdp::encodeFileEnd(end));
    };

    // ① 没有操作权：整份文件都不该落盘，也不该留下任何痕迹
    sendWholeFile(filePeer, QStringLiteral("不给.txt"));
    QTest::qWait(600);
    QVERIFY2(landed.isEmpty(), "没持操作权时不该往本机硬盘写文件");
    QCOMPARE(QDir(recvDir.path()).entryList(QDir::Files).size(), 0);

    // ② 拿到操作权：同样的帧就要落地、内容与 sha 都要对上
    lanrdp::Frame grant;
    grant.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenGrant);
    peer->sendFrame(grant);
    QTRY_VERIFY(conn.hasToken());

    sendWholeFile(filePeer, QStringLiteral("给我.txt"));
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 1, 15000);

    QCOMPARE(QFileInfo(landed.first()).fileName(), QStringLiteral("给我.txt"));
    QFile back(landed.first());
    QVERIFY(back.open(QIODevice::ReadOnly));
    QCOMPARE(back.readAll(), body);

    conn.disconnectNow();
}

// 协议 v9：控制鉴权成功后自动建立文件通道（第二条 TCP，用控制端收到的票据绑定）。
// 文件帧只走文件通道 —— 控制通道上不该出现任何文件相关帧（角色隔离）。
void TestClientConnection::fileChannelOpensAutomaticallyAndCarriesFiles()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());
    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(path);
                     });

    // 控制会话收到的全部帧类型：文件相关帧一律不该出现在这里
    QList<std::uint8_t> controlTypes;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&controlTypes](lanrdp::Session *control) {
                         QObject::connect(control, &lanrdp::Session::frameReceived, control,
                                          [&controlTypes](const lanrdp::Frame &frame) {
                                              controlTypes.append(frame.type);
                                          });
                     });
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver](lanrdp::Session *file, lanrdp::Session *) {
                         QObject::connect(file, &lanrdp::Session::frameReceived, receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    QSignalSpy fileChanges(&conn, &lanrdp::ClientConnection::fileChannelChanged);
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QVERIFY2(conn.ready(), "文件通道就绪时控制连接应仍处于已连接状态");
    QVERIFY2(!fileChanges.isEmpty() && fileChanges.last().value(0).toBool(),
             "文件通道就绪后应发出 fileChannelChanged(true)");
    QTRY_COMPARE_WITH_TIMEOUT(host.fileChannelCount(), 1, 3000);

    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    const QByteArray payload = QByteArray(64 * 1024, 'x') + QByteArrayLiteral("tail");
    const QString    path    = QDir(sendDir.path()).absoluteFilePath(QStringLiteral("单向.bin"));
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(payload);
    }

    QVERIFY2(conn.sendFile(path), "文件通道就绪后 sendFile 应能启动");
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 1, 15000);
    QCOMPARE(QFileInfo(landed.first()).fileName(), QStringLiteral("单向.bin"));
    QFile back(landed.first());
    QVERIFY(back.open(QIODevice::ReadOnly));
    QCOMPARE(back.readAll(), payload);

    for (const std::uint8_t type : controlTypes) {
        QVERIFY2(!lanrdp::isFileRelatedFrame(type),
                 qPrintable(QStringLiteral("控制通道上出现了文件相关帧，type=%1").arg(type)));
    }

    conn.disconnectNow();
}

// 文件通道断开 ≠ 控制断开：控制连接与操作权都保留，文件通道用同一票据自动重连，
// 重连后能继续发文件（重连是文件通道自己的事，不该触发 connectionLost）。
void TestClientConnection::fileChannelDisconnectKeepsControlAndReconnects()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());
    auto receiver = std::make_unique<lanrdp::FileReceiver>(recvDir.path());
    wireResultReplies(receiver.get());
    QStringList landed;
    QObject::connect(receiver.get(), &lanrdp::FileReceiver::finished, receiver.get(),
                     [&landed](bool ok, const QString &path, const QString &) {
                         if (ok)
                             landed.append(path);
                     });

    lanrdp::Session *controlPeer = nullptr;
    lanrdp::Session *firstFile   = nullptr;
    int              fileReadyCount = 0;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&controlPeer](lanrdp::Session *control) { controlPeer = control; });
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&receiver, &firstFile, &fileReadyCount](lanrdp::Session *file,
                                                              lanrdp::Session *) {
                         if (!firstFile)
                             firstFile = file;
                         ++fileReadyCount;
                         QObject::connect(file, &lanrdp::Session::frameReceived, receiver.get(),
                                          [&receiver, file](const lanrdp::Frame &frame) {
                                              receiver->onFrame(file, frame);
                                          });
                     });

    lanrdp::ClientConnection conn;
    conn.setFileReconnectBaseDelayMs(500);   // 压到毫秒级，别真等 1 s 退避
    QSignalSpy lost(&conn, &lanrdp::ClientConnection::connectionLost);
    QList<bool> fileChanges;
    QObject::connect(&conn, &lanrdp::ClientConnection::fileChannelChanged, &conn,
                     [&fileChanges](bool ready) { fileChanges.append(ready); });
    QStringList logs;
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&logs](const QString &line) { logs.append(line); });

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QTRY_VERIFY(controlPeer != nullptr);
    QTRY_VERIFY(firstFile != nullptr);
    QCOMPARE(fileReadyCount, 1);

    // 先拿操作权：文件通道断开后它必须原样保留（令牌挂在控制会话上）
    lanrdp::Frame grant;
    grant.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenGrant);
    controlPeer->sendFrame(grant);
    QTRY_VERIFY(conn.hasToken());

    // 服务端切断文件通道（模拟对端回收 / 网络抖动）
    firstFile->socket()->disconnectFromHost();
    QTRY_VERIFY_WITH_TIMEOUT(!conn.fileChannelReady(), 5000);

    // 控制连接不动：ready 仍为 true，没有 connectionLost，服务端控制会话仍在
    QVERIFY2(conn.ready(), "文件通道断开不应把控制连接拆掉");
    QCOMPARE(lost.count(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(host.fileChannelCount(), 0, 3000);

    // 断开期间发文件应被本地拒绝并留下原因（不能静默失败）
    QTemporaryDir sendDir;
    QVERIFY(sendDir.isValid());
    const QString path = QDir(sendDir.path()).absoluteFilePath(QStringLiteral("重连后.bin"));
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArrayLiteral("after-reconnect-payload"));
    }
    QVERIFY2(!conn.sendFile(path), "文件通道未就绪时 sendFile 应拒绝");
    QVERIFY2(logs.join(QLatin1Char('\n')).contains(QStringLiteral("文件通道尚未就绪")),
             qPrintable(logs.join(QLatin1Char('\n'))));

    // 自动重连（同一票据）成功；令牌仍在
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 8000);
    QTRY_COMPARE_WITH_TIMEOUT(fileReadyCount, 2, 8000);
    QVERIFY2(conn.ready(), "文件通道重连后控制连接应仍然就绪");
    QVERIFY2(conn.hasToken(), "文件通道断开/重连不应影响操作权");
    QCOMPARE(lost.count(), 0);

    // 重连后文件照常发得出去
    QVERIFY2(conn.sendFile(path), "文件通道重连后 sendFile 应能启动");
    QTRY_COMPARE_WITH_TIMEOUT(landed.size(), 1, 15000);
    QCOMPARE(QFileInfo(landed.first()).fileName(), QStringLiteral("重连后.bin"));

    QVERIFY2(fileChanges.size() >= 3 && fileChanges.first() && !fileChanges.at(1)
                 && fileChanges.last(),
             "文件通道信号序列应为 true → false → true");

    conn.disconnectNow();
}

// 主动断开 / teardown：文件通道一并关闭，且不会再被退避定时器拉起来。
void TestClientConnection::teardownClosesFileChannelWithoutReconnect()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    int fileReadyCount = 0;
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&fileReadyCount](lanrdp::Session *, lanrdp::Session *) {
                         ++fileReadyCount;
                     });

    lanrdp::ClientConnection conn;
    conn.setFileReconnectBaseDelayMs(100);
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(fileReadyCount, 1, 3000);

    // ① 用户点【断开】
    conn.disconnectNow();
    QVERIFY(!conn.ready());
    QVERIFY(!conn.fileChannelReady());
    QTRY_COMPARE_WITH_TIMEOUT(host.fileChannelCount(), 0, 3000);
    QTest::qWait(500);   // 远超 100 ms 的基准退避
    QCOMPARE(fileReadyCount, 1);
    QVERIFY(!conn.fileChannelReady());

    // ② 直接 teardown（如上层拆会话）：同样关掉文件通道，不重连
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(fileReadyCount, 2, 3000);

    conn.teardown();
    QVERIFY(!conn.ready());
    QVERIFY(!conn.fileChannelReady());
    QTRY_COMPARE_WITH_TIMEOUT(host.fileChannelCount(), 0, 3000);
    QTest::qWait(500);
    QCOMPARE(fileReadyCount, 2);
    QVERIFY(!conn.fileChannelReady());
}

// 对端取消发送（FILE_CANCEL）经文件通道到达：半截文件必须立刻从磁盘上清掉。
// v8 及之前控制通道没有转发 FILE_CANCEL —— 取消后残file 会一直留在硬盘上直到超时。
void TestClientConnection::fileCancelOnFileChannelRemovesPartialFile()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *controlPeer = nullptr;
    lanrdp::Session *filePeer    = nullptr;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&controlPeer](lanrdp::Session *control) { controlPeer = control; });
    QObject::connect(&host, &lanrdp::HostServer::fileChannelReady, &host,
                     [&filePeer](lanrdp::Session *file, lanrdp::Session *) { filePeer = file; });

    QTemporaryDir recvDir;
    QVERIFY(recvDir.isValid());

    lanrdp::ClientConnection conn;
    conn.setReceiveDir(recvDir.path());
    QSignalSpy finished(&conn, &lanrdp::ClientConnection::fileReceived);

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY_WITH_TIMEOUT(conn.ready(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QTRY_VERIFY(controlPeer != nullptr);
    QTRY_VERIFY(filePeer != nullptr);

    // 先给操作权：入站文件受 hasToken_ 门控
    lanrdp::Frame grant;
    grant.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenGrant);
    controlPeer->sendFrame(grant);
    QTRY_VERIFY(conn.hasToken());

    lanrdp::FileHeader header;
    header.transferId = 77;
    header.name       = QStringLiteral("半截.bin");
    header.totalSize  = 4096;
    filePeer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::FileHeader),
                        lanrdp::encodeFileHeader(header));

    lanrdp::FileChunk chunk;
    chunk.transferId = 77;
    chunk.offset     = 0;
    chunk.data       = QByteArray(128, 'p');
    filePeer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::FileChunk),
                        lanrdp::encodeFileChunk(chunk));

    // 半截文件已经落到接收目录（给取消一个有东西可清的现场）
    QTRY_COMPARE_WITH_TIMEOUT(QDir(recvDir.path()).entryList(QDir::Files).size(), 1, 3000);
    QCOMPARE(QDir(recvDir.path()).entryList(QDir::Files).first(), QStringLiteral("半截.bin"));

    filePeer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::FileCancel),
                        lanrdp::encodeFileCancel(77));

    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 5000);
    QVERIFY2(!finished.first().value(0).toBool(), "被取消的传输必须按失败结算");
    QVERIFY2(finished.first().value(2).toString().contains(QStringLiteral("取消")),
             qPrintable(finished.first().value(2).toString()));
    QVERIFY2(QDir(recvDir.path()).entryList(QDir::Files).isEmpty(),
             "取消后半截文件必须从磁盘清掉");

    conn.disconnectNow();
}

// 令牌申请被拒时给一行可见提示（对方已锁定 / 已有其他控制端持有）：
// 否则控制端只看到操作没有反应，原因只能去被控端日志里找。
// 持着令牌被收回（机主收回 / 开了遮挡）仍走「已被对方收回」那条，不能误报成申请被拒。
void TestClientConnection::rejectedTokenRequestLogsRefusal()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer = nullptr;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer](lanrdp::Session *session) {
                         peer = session;
                         // 模拟「已锁定 / 已有其他控制端持有」：每个 TokenReq 都回 TokenRelease
                         QObject::connect(session, &lanrdp::Session::frameReceived, session,
                                          [session](const lanrdp::Frame &f) {
                                              if (f.type
                                                  != static_cast<std::uint8_t>(
                                                      lanrdp::FrameType::TokenReq))
                                                  return;
                                              lanrdp::Frame release;
                                              release.type = static_cast<std::uint8_t>(
                                                  lanrdp::FrameType::TokenRelease);
                                              session->sendFrame(release);
                                          });
                     });

    lanrdp::ClientConnection conn;
    conn.setInputEnabled(true);
    QSignalSpy logs(&conn, &lanrdp::ClientConnection::logMessage);
    QSignalSpy rejected(&conn, &lanrdp::ClientConnection::tokenRequestRejected);
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    QTRY_VERIFY(peer != nullptr);

    auto hasLog = [&logs](const QString &needle) {
        for (const QList<QVariant> &args : logs) {
            if (args.value(0).toString().contains(needle))
                return true;
        }
        return false;
    };

    // 连上后自动申请一次 → 被拒：必须有一行提示，且仍未持有操作权
    QTRY_VERIFY_WITH_TIMEOUT(hasLog(QStringLiteral("操作权申请被拒")), 3000);
    QVERIFY(!conn.hasToken());

    // 对方之后解锁并授予：正常拿到令牌
    lanrdp::Frame grant;
    grant.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenGrant);
    peer->sendFrame(grant);
    QTRY_VERIFY(conn.hasToken());

    // 持令牌后被收回（如开了遮挡）：只提示「已被对方收回」，不追加申请被拒
    lanrdp::Frame release;
    release.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenRelease);
    peer->sendFrame(release);
    QTRY_VERIFY(!conn.hasToken());
    QTRY_VERIFY_WITH_TIMEOUT(hasLog(QStringLiteral("操作权已被对方收回")), 3000);

    int refused = 0;
    for (const QList<QVariant> &args : logs) {
        if (args.value(0).toString().contains(QStringLiteral("操作权申请被拒")))
            ++refused;
    }
    QCOMPARE(refused, 1);
    // 界面提示走独立信号：只在「申请被拒」发一次；持令牌被收回不该触发它
    QCOMPARE(rejected.count(), 1);

    conn.disconnectNow();
}

// 令牌申请被拒后进入冷却：同一波按键不再反复发 TokenReq（否则被控端要被刷爆）。
void TestClientConnection::rejectedTokenRequestCoolsDown()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer        = nullptr;
    int              tokenRequests = 0;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer, &tokenRequests](lanrdp::Session *session) {
                         peer = session;
                         // 模拟「已有人持令牌 / 已锁定」：每个 TokenReq 都回 TokenRelease
                         QObject::connect(session, &lanrdp::Session::frameReceived, session,
                                          [session, &tokenRequests](const lanrdp::Frame &f) {
                                              if (f.type
                                                  != static_cast<std::uint8_t>(
                                                      lanrdp::FrameType::TokenReq))
                                                  return;
                                              ++tokenRequests;
                                              lanrdp::Frame release;
                                              release.type = static_cast<std::uint8_t>(
                                                  lanrdp::FrameType::TokenRelease);
                                              session->sendFrame(release);
                                          });
                     });

    lanrdp::ClientConnection conn;
    conn.setInputEnabled(true);
    conn.setTokenRetryCooldownMs(600);
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    QTRY_VERIFY(peer != nullptr);
    QTRY_COMPARE(tokenRequests, 1);   // 连上后自动申请一次

    // 等客户端收到拒绝并进入冷却：此刻在途闩已复位，但仍不许再申请
    QTest::qWait(150);
    QVERIFY2(!conn.canRequestToken(), "冷却期间不该允许立刻重新申请");

    lanrdp::InputEvent down;
    down.kind = lanrdp::InputKind::KeyDown;
    down.vk   = 0x87;   // VK_F24
    for (int i = 0; i < 10; ++i) {
        QTest::qWait(10);
        conn.sendInput(down);
    }
    QCOMPARE(tokenRequests, 1);   // 冷却期内一次都没重发

    // 冷却结束：恢复可申请，下一次按键就能发出新的 TokenReq
    QTRY_VERIFY_WITH_TIMEOUT(conn.canRequestToken(), 2000);
    conn.sendInput(down);
    QTRY_COMPARE_WITH_TIMEOUT(tokenRequests, 2, 2000);

    conn.disconnectNow();
}

// 文本直送：门控与键鼠输入同级（发送端先看总开关与操作权），载荷严格按
// encodeInputText 的契约走，空串 / 超过上限在本地就拒掉、一帧都不发。
void TestClientConnection::sendTextSendsInputText()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer          = nullptr;
    QStringList      texts;
    int              tokenRequests = 0;
    // 帧监听挂在 clientAuthenticated 里：连上后会**自动**申请一次令牌，
    // 挂晚了就看不见这一帧（只能在会话回调里接，不能等 ready 之后再接）。
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer, &texts, &tokenRequests](lanrdp::Session *session) {
                         peer = session;
                         QObject::connect(session, &lanrdp::Session::frameReceived, session,
                                          [&texts, &tokenRequests](const lanrdp::Frame &f) {
                                              if (f.type == static_cast<std::uint8_t>(
                                                                lanrdp::FrameType::InputText)) {
                                                  if (auto decoded = lanrdp::decodeInputText(
                                                          f.payload))
                                                      texts << *decoded;
                                                  else
                                                      texts << QStringLiteral("<非法载荷>");
                                              } else if (f.type
                                                         == static_cast<std::uint8_t>(
                                                             lanrdp::FrameType::TokenReq)) {
                                                  ++tokenRequests;
                                              }
                                          });
                     });

    lanrdp::ClientConnection conn;
    QVERIFY2(!conn.sendText(QStringLiteral("未连接")), "没连上时不该发送");

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    // 等文件通道也握手完（v10 KDF 下它比控制通道晚 ~240 ms）—— 否则它后续的
    // 「就绪」日志会插到下面 logs.last() 检查之前，让断言随调度抖动。
    QTRY_VERIFY_WITH_TIMEOUT(conn.fileChannelReady(), 5000);
    QTRY_VERIFY(peer != nullptr);
    QTRY_COMPARE(tokenRequests, 1);   // 连上后自动申请一次

    QStringList logs;
    QObject::connect(&conn, &lanrdp::ClientConnection::logMessage, &conn,
                     [&logs](const QString &line) { logs << line; });

    conn.setInputEnabled(true);

    // 空串 / 超过码元上限：本地直接拒，不发帧也不多发申请
    QVERIFY2(!conn.sendText(QString()), "空串不该发送");
    QVERIFY2(!conn.sendText(QString(lanrdp::kMaxInputTextUnits + 1, QLatin1Char('a'))),
             "超过码元上限不该发送");
    QTest::qWait(50);
    QVERIFY(texts.isEmpty());
    QCOMPARE(tokenRequests, 1);

    // ① 没操作权：返回失败、不丢字（调用方保留内容），申请在途时不再重复发
    QVERIFY2(!conn.hasToken(), "被控端没发令牌时本端不该自认为持有操作权");
    QVERIFY2(!conn.sendText(QStringLiteral("还没拿到操作权")), "没操作权时不该声称发送成功");
    QTest::qWait(100);
    QCOMPARE(tokenRequests, 1);
    QVERIFY2(texts.isEmpty(), "没操作权时不该有 INPUT_TEXT 发到对端");
    QVERIFY2(!logs.isEmpty() && logs.last().contains(QStringLiteral("操作权")),
             qPrintable(logs.join(QLatin1Char('\n'))));

    // ② 拿到操作权：同一段文字按 UTF-16 码元原样到达（中文 + emoji 代理对都要过）
    lanrdp::Frame grant;
    grant.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenGrant);
    peer->sendFrame(grant);
    QTRY_VERIFY(conn.hasToken());

    const QString payload = QStringLiteral("Hello, 中文！😀");
    QVERIFY2(conn.sendText(payload), "持操作权 + 总开关打开时发送应成功");
    QTRY_COMPARE_WITH_TIMEOUT(texts.size(), 1, 2000);
    QCOMPARE(texts.first(), payload);

    // ③ 全局键鼠开关关着：拒发、不产生新帧
    conn.setInputEnabled(false);
    QVERIFY2(!conn.sendText(QStringLiteral("关着总开关")), "键鼠总开关关着时不该发送");
    QTest::qWait(100);
    QCOMPARE(texts.size(), 1);

    conn.disconnectNow();
}

// M-3：选屏与输入 / 剪贴板同一道门 —— 未持操作权时本地拦截（只申请、不发帧）；
// 持操作权后发出；若对端未采纳（回来的屏列表 current 没落到请求那块，例如操作权
// 刚好被收回 / 那块屏不可用），必须发 screenSelectRejected 让界面给出明确提示，
// 而不是让用户以为点了没反应。
void TestClientConnection::selectScreenRequiresTokenAndReportsRejection()
{
    QVector<quint8> requested;

    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer = nullptr;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer](lanrdp::Session *session) { peer = session; });

    lanrdp::ClientConnection conn;
    QSignalSpy logs(&conn, &lanrdp::ClientConnection::logMessage);
    QSignalSpy rejected(&conn, &lanrdp::ClientConnection::screenSelectRejected);
    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    QTRY_VERIFY(peer != nullptr);

    QObject::connect(peer, &lanrdp::Session::frameReceived, peer,
                     [&requested](const lanrdp::Frame &f) {
                         if (f.type
                             != static_cast<std::uint8_t>(lanrdp::FrameType::ScreenSelect))
                             return;
                         if (auto idx = lanrdp::decodeScreenSelect(f.payload))
                             requested.append(*idx);
                     });

    auto hasLog = [&logs](const QString &needle) {
        for (const QList<QVariant> &args : logs) {
            if (args.value(0).toString().contains(needle))
                return true;
        }
        return false;
    };

    // 双屏列表（current = 0）：先让客户端知道有哪几块屏可切
    lanrdp::ScreenList list;
    lanrdp::ScreenInfo s0;
    s0.x = 0; s0.y = 0; s0.width = 1920; s0.height = 1080; s0.primary = true;
    lanrdp::ScreenInfo s1;
    s1.x = 1920; s1.y = 0; s1.width = 1920; s1.height = 1080; s1.primary = false;
    list.screens << s0 << s1;
    list.current = 0;
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenList),
                    lanrdp::encodeScreenList(list));
    QTRY_VERIFY(conn.hasScreenList());

    // ① 未持操作权：本地拦截 —— 不发 SCREEN_SELECT，日志里给出明确原因
    QVERIFY(!conn.hasToken());
    QVERIFY2(!conn.selectScreen(1), "未持操作权时不该声称已发出选屏请求");
    QTest::qWait(150);
    QVERIFY2(requested.isEmpty(), "未持操作权时不该有 SCREEN_SELECT 发到对端");
    QVERIFY2(hasLog(QStringLiteral("切换屏幕需要操作权")),
             "未持操作权选屏应当记一行明确提示");

    // ② 拿到操作权：请求真的发出
    lanrdp::Frame grant;
    grant.type = static_cast<std::uint8_t>(lanrdp::FrameType::TokenGrant);
    peer->sendFrame(grant);
    QTRY_VERIFY(conn.hasToken());
    QVERIFY(conn.selectScreen(1));
    QTRY_COMPARE(requested.size(), 1);
    QCOMPARE(requested.last(), quint8(1));

    // ③ 对端未采纳：回来的列表仍停在 0（如操作权途中被收回）⇒ 必须报拒绝信号
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenList),
                    lanrdp::encodeScreenList(list));
    QTRY_COMPARE(rejected.count(), 1);
    QVERIFY2(hasLog(QStringLiteral("切换屏幕未生效")), "被拒时应有明确提示日志");

    // ④ 再次请求并被采纳（current = 1）：不再额外报拒绝
    QVERIFY(conn.selectScreen(1));
    QTRY_COMPARE(requested.size(), 2);
    lanrdp::ScreenList accepted = list;
    accepted.current = 1;
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenList),
                    lanrdp::encodeScreenList(accepted));
    QTRY_COMPARE(int(conn.screenList().current), 1);
    QTest::qWait(100);
    QCOMPARE(rejected.count(), 1);

    conn.disconnectNow();
}

void TestClientConnection::cursorFramesEmitSignalsAndResetOnDisconnect()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer = nullptr;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer](lanrdp::Session *session) { peer = session; });

    lanrdp::ClientConnection conn;
    QSignalSpy posSpy(&conn, &lanrdp::ClientConnection::cursorPosChanged);
    QSignalSpy shapeSpy(&conn, &lanrdp::ClientConnection::cursorShapeChanged);
    QSignalSpy resetSpy(&conn, &lanrdp::ClientConnection::cursorReset);
    QVERIFY(posSpy.isValid());
    QVERIFY(shapeSpy.isValid());
    QVERIFY(resetSpy.isValid());

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    QTRY_VERIFY(peer != nullptr);

    // 合法位置帧 -> 信号带回可见性 + 归一化坐标
    lanrdp::CursorPos pos;
    pos.visible = true;
    pos.nx      = 1234;
    pos.ny      = 5678;
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::CursorPos),
                    lanrdp::encodeCursorPos(pos));
    QTRY_COMPARE_WITH_TIMEOUT(posSpy.count(), 1, 2000);
    QCOMPARE(posSpy.at(0).at(0).toBool(), true);
    QCOMPARE(posSpy.at(0).at(1).value<quint16>(), quint16(1234));
    QCOMPARE(posSpy.at(0).at(2).value<quint16>(), quint16(5678));

    // 合法形状帧 -> 信号带着完整形状（含归一化显示尺寸与预乘像素）
    lanrdp::CursorShape shape;
    shape.width  = 2;
    shape.height = 2;
    shape.normW  = 1000;
    shape.normH  = 2000;
    shape.pixels = QByteArray(2 * 2 * 4, char(0x33));
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::CursorShape),
                    lanrdp::encodeCursorShape(shape));
    QTRY_COMPARE_WITH_TIMEOUT(shapeSpy.count(), 1, 2000);
    const auto got = shapeSpy.at(0).at(0).value<lanrdp::CursorShape>();
    QCOMPARE(got.width, shape.width);
    QCOMPARE(got.height, shape.height);
    QCOMPARE(got.normW, shape.normW);
    QCOMPARE(got.normH, shape.normH);
    QCOMPARE(got.pixels, shape.pixels);

    // 坏载荷静默丢弃：不能把脏数据当光标状态，也不能断掉整条连接
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::CursorPos),
                    QByteArrayLiteral("xx"));
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::CursorShape),
                    QByteArrayLiteral("yy"));
    QTest::qWait(120);
    QCOMPARE(posSpy.count(), 1);
    QCOMPARE(shapeSpy.count(), 1);
    QVERIFY(conn.ready());

    // 断连：这一格的光标叠层收起
    conn.disconnectNow();
    QTRY_VERIFY_WITH_TIMEOUT(resetSpy.count() >= 1, 2000);
}

// v11：对端隐私遮挡状态帧。
//   · 收到 [1] → curtainChanged(true)，重复发 [1] 不重播（幂等）；
//   · 坏载荷静默丢弃，不影响连接；
//   · 拆除连接时若仍处于遮挡，补发一次 curtainChanged(false)（上层才会撤掉黑遮罩）。
void TestClientConnection::screenCurtainFrameEmitsSignalAndResetsOnTeardown()
{
    lanrdp::HostServer host(QStringLiteral("secret"));
    lanrdp::AuthBackoff::Config cfg;
    cfg.baseDelayMs = 0;
    cfg.maxDelayMs  = 0;
    host.setBackoffConfig(cfg);
    QVERIFY(host.listen(0, QHostAddress::LocalHost));

    lanrdp::Session *peer = nullptr;
    QObject::connect(&host, &lanrdp::HostServer::clientAuthenticated, &host,
                     [&peer](lanrdp::Session *session) { peer = session; });

    lanrdp::ClientConnection conn;
    QSignalSpy curtainSpy(&conn, &lanrdp::ClientConnection::curtainChanged);
    QVERIFY(curtainSpy.isValid());

    conn.connectTo(QStringLiteral("127.0.0.1"), host.port(), QStringLiteral("secret"));
    QTRY_VERIFY(conn.ready());
    QTRY_VERIFY(peer != nullptr);

    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain),
                    lanrdp::encodeScreenCurtain(true));
    QTRY_COMPARE_WITH_TIMEOUT(curtainSpy.count(), 1, 2000);
    QCOMPARE(curtainSpy.at(0).at(0).toBool(), true);

    // 重复发同一状态：幂等（不重复触发上层重绘）
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain),
                    lanrdp::encodeScreenCurtain(true));
    QTest::qWait(100);
    QCOMPARE(curtainSpy.count(), 1);

    // 坏载荷静默丢弃，连接不受影响
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain),
                    QByteArray(2, char(1)));
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain),
                    QByteArray(1, char(2)));
    QTest::qWait(100);
    QCOMPARE(curtainSpy.count(), 1);
    QVERIFY(conn.ready());

    // 正常解除
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain),
                    lanrdp::encodeScreenCurtain(false));
    QTRY_COMPARE_WITH_TIMEOUT(curtainSpy.count(), 2, 2000);
    QCOMPARE(curtainSpy.at(1).at(0).toBool(), false);

    // 再次遮挡后直接断连：拆除时必须补发 false
    peer->sendFrame(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain),
                    lanrdp::encodeScreenCurtain(true));
    QTRY_COMPARE_WITH_TIMEOUT(curtainSpy.count(), 3, 2000);
    QCOMPARE(curtainSpy.at(2).at(0).toBool(), true);

    conn.disconnectNow();
    QTRY_VERIFY_WITH_TIMEOUT(curtainSpy.count() >= 4, 2000);
    QCOMPARE(curtainSpy.last().at(0).toBool(), false);
}

QTEST_GUILESS_MAIN(TestClientConnection)
#include "test_clientconnection.moc"
