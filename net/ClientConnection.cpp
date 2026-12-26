#include "net/ClientConnection.h"

#include "common/ConnectionHints.h"
#include "net/Auth.h"
#include "net/FileReceiver.h"
#include "net/FileSendQueue.h"
#include "net/Session.h"
#include "net/TcpRtt.h"
#include "protocol/Clipboard.h"
#include "protocol/FileChannel.h"
#include "protocol/FileTransfer.h"
#include "protocol/H264Frame.h"
#include "protocol/ScreenCurtain.h"
#include "protocol/ScreenFrame.h"
#include "viewer/DecoderWorker.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QTimer>
#include <QVector>

#include <algorithm>

namespace lanrdp {

namespace {
// 控制端心跳 / 死链判定。与 HostServer 侧同值（3 s / 10 s）。
constexpr int kHeartbeatIntervalMs = 3000;
constexpr int kClientDeadTimeoutMs = 10000;

// 自动重连退避上限。1 → 2 → 4 → 8 → 16 → 30 s 封顶。
constexpr int kReconnectMaxDelayMs = 30000;

// 文件通道退避上限（协议 v9）：1 → 2 → 4 → 8 → 10 s 封顶。
constexpr int kFileReconnectMaxDelayMs = 10000;
// 文件通道握手超时：超过这段时间没有 HANDSHAKE_OK / DENY 就重连。
constexpr int kFileAuthTimeoutMs = 10000;

// H.264 解码器连续打开失败多少次才判「本机不可用」。
// 单次失败可能只是瞬态（系统临时没资源、别的程序正占着解码器），
// 一次性放弃会让画面永久黑屏；但一直重试又白烧 CPU，故取一个小上限。
constexpr int kMaxDecoderOpenFailures = 3;
} // namespace

ClientConnection::ClientConnection(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<lanrdp::CursorShape>("lanrdp::CursorShape");

    // 发送队列：传输 id 的随机起点、串行排队、失败整批放弃都在它里面。
    fileQueue_ = new FileSendQueue(this);
    connect(fileQueue_, &FileSendQueue::started, this, &ClientConnection::fileStarted);
    connect(fileQueue_, &FileSendQueue::progress, this, &ClientConnection::fileProgress);
    connect(fileQueue_, &FileSendQueue::finished, this, &ClientConnection::fileFinished);
    connect(fileQueue_, &FileSendQueue::logMessage, this, &ClientConnection::logMessage);
    connect(fileQueue_, &FileSendQueue::skippedEmptyFiles, this,
            [this](int count, bool anyLeft) {
                const QString text =
                    anyLeft ? tr("已跳过 %1 个空文件（0 字节无法传输）").arg(count)
                            : tr("没有可发送的文件：选中的都是空文件（已跳过 %1 个）").arg(count);
                emit logMessage(text);
                emit statusMessage(text);
            });

    // 收到的文件默认落「下载」目录：对方推过来的东西不该散落在当前工作目录
    //（从快捷方式启动时那是 exe 所在目录，往往不可写）。
    receiveDir_ = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);

    // 定时器**每连接一份**：控制端的判死与退避天然按连接记，连接数 ≤4 开销可忽略。
    heartbeatTimer_ = new QTimer(this);
    heartbeatTimer_->setInterval(kHeartbeatIntervalMs);
    connect(heartbeatTimer_, &QTimer::timeout, this, &ClientConnection::onHeartbeatTick);

    reconnectTimer_ = new QTimer(this);
    reconnectTimer_->setSingleShot(true);
    connect(reconnectTimer_, &QTimer::timeout, this, &ClientConnection::onReconnectTimeout);

    // 文件通道（协议 v9）：独立的重连 / 握手超时定时器。
    fileReconnectTimer_ = new QTimer(this);
    fileReconnectTimer_->setSingleShot(true);
    connect(fileReconnectTimer_, &QTimer::timeout, this,
            &ClientConnection::onFileReconnectTimeout);

    fileAuthTimeout_ = new QTimer(this);
    fileAuthTimeout_->setSingleShot(true);
    connect(fileAuthTimeout_, &QTimer::timeout, this, &ClientConnection::onFileAuthTimeout);
}

ClientConnection::~ClientConnection()
{
    // 退出路径必须先掐断网络信号：QTcpSocket 的析构会**同步**发 disconnected，
    // 而此刻上层（MainWindow）可能已在拆子控件 —— 让它回调进已半销毁的对象会崩。
    // （这条经验来自 MainWindow 析构里同等处理的那段注释。）
    if (session_ && session_->socket())
        session_->socket()->disconnect();
    if (fileSession_ && fileSession_->socket())
        fileSession_->socket()->disconnect();

    if (heartbeatTimer_)
        heartbeatTimer_->stop();
    if (reconnectTimer_)
        reconnectTimer_->stop();
    if (fileReconnectTimer_)
        fileReconnectTimer_->stop();
    if (fileAuthTimeout_)
        fileAuthTimeout_->stop();

    if (fileQueue_) {
        fileQueue_->abort();
        fileQueue_->setSession(nullptr);
    }
    if (fileReceiver_)
        fileReceiver_->abort();   // 半截文件不留：它会骗人
    if (decoder_) {
        // stop() 内部 quit()+wait()，保证解码线程**已经退出**才 delete。
        // 不能只 delete —— QThread 仍在跑时被析构会直接 abort 进程。
        decoder_->stop();
        delete decoder_;
        decoder_ = nullptr;
    }
    // session_ / authClient_ / socket 都是 this 的子对象，交给 QObject 析构统一回收。
}

// ---------------------------------------------------------------------------
// 连接生命周期
// ---------------------------------------------------------------------------

void ClientConnection::connectTo(const QString &host, quint16 port, const QString &password,
                                 bool keepBackoff)
{
    teardown();
    handshakeReported_ = false;
    authRejected_      = false;   // 新的一次尝试：重新给「口令可能已被改对」的机会
    // 音频格式是**上一条会话**的事实，新会话要重新听说（对端接入新目标时会补发配置）。
    // 留着旧的会让播放端按错的采样率起来 —— 听起来是慢放/快放。
    hasAudioFormat_ = false;

    // 记下这次连接的参数（断线后重连要用 —— 口令以前只活在输入框里），
    // 并清掉「用户主动断开」标记；若已有重连在排队，这次连接直接把它顶掉。
    //
    // ⚠️ 只停定时器、**不无条件清零退避计数**：自动重连也走这条函数
    //（scheduleReconnect → onReconnectTimeout → connectTo），在这里清零等于
    // 每轮都把计数抹掉，退避恒为 1 倍基准（真机日志里 24 行全是「第 1 次」）。
    if (reconnectTimer_)
        reconnectTimer_->stop();
    if (!keepBackoff)
        reconnectAttempt_ = 0;

    userInitiatedDisconnect_ = false;
    lastHost_                = host;
    lastPort_                = port;
    lastPassword_            = password;

    // 心跳从「开始尝试连接」就跑起来 —— 如果 TCP 连上了但对端不回应握手（对端卡死），
    // 也要能被判死并继续退避重试，而不是永远挂在那儿。
    attemptTimer_.start();
    if (heartbeatTimer_)
        heartbeatTimer_->start();

    auto *socket   = new QTcpSocket(this);

    // 🔴 局域网直连工具**绝不走代理** —— 必须显式关掉。
    //
    // 缘起（真机部署时暴露的 bug）：`QTcpSocket` 默认的 proxy 是 `DefaultProxy`，
    // Qt 据此解析**系统代理**（Windows 的 Internet Settings，或环境变量 `*_proxy`）。
    // 后果很割裂：连 `127.0.0.1` 一切正常（本机地址通常在代理的 bypass 名单里），
    // 而连**局域网 IP** 会被代理拦下，报
    // RESULT DENY The proxy type is invalid for this operation
    // 现场表现就是「另一台机器明明跑着被控端、端口口令都对，就是连不上」——
    // 极易误判成网络/防火墙问题（第一反应都是去查防火墙）。
    // 用户关掉系统代理就好了，但这不该由用户承担。
    //
    // 设在这里而不是在 `main.cpp` 里做全局 `setApplicationProxy`：① 精确到「发起连接
    // 的那个 socket」，语义最清楚；② **可测**（见 tests/test_clientconnection.cpp）。
    // 重连走的是同一条路（onReconnectTimeout → connectTo），所以这一处就覆盖全部路径。
    socket->setProxy(QNetworkProxy::NoProxy);

    session_       = new Session(socket, this);
    authClient_    = new AuthClient(session_, password, this);

    // 会话一建好就通知上层刷按钮：`stateChanged` 让【断开】在
    // 「TCP 已连上但还在等握手」这段窗口期也可点（旧实现里 updateConnectionUi 会把
    // 未握手的会话也算进可用性）。
    emit stateChanged();

    connect(session_, &Session::frameReceived, this,
            [this](const Frame &frame) { handleFrame(frame); });

    connect(authClient_, &AuthClient::succeeded, this, [this, host, port]() {
        if (handshakeReported_)
            return;
        handshakeReported_ = true;
        ready_             = true;
        reconnectAttempt_  = 0;  // 连上了，退避计数清零
        // 协议 v9：发送队列不再绑到控制会话 —— 文件只走文件通道（收到票据后另建）。
        emit logMessage(QStringLiteral("已连接到 %1:%2").arg(host).arg(port));

        // 连接成功后自动请求输入令牌（先连先得；抢不到点画面可重试）
        requestToken();

        emit readyChanged(true);
        emit stateChanged();
        emit handshakeFinished(true, QStringLiteral("connected to %1:%2").arg(host).arg(port));
    });

    connect(authClient_, &AuthClient::failed, this, [this](AuthClient::FailReason reason) {
        if (handshakeReported_)
            return;
        handshakeReported_ = true;
        ready_             = false;
        // 被拒 / 握手前断开都不是网络故障：重连只会再撞一次（每次都在被控端记一笔
        // 失败退避），满员重连在对方空出名额前也不会成功。标记下来让重连判定短路。
        authRejected_      = true;
        if (reason == AuthClient::FailReason::Denied) {
            emit logMessage(QStringLiteral("对方拒绝了连接：口令不正确或对方连接数已满（已停止自动重连）"));
            emit statusMessage(tr("对方拒绝连接：口令不正确或对方连接数已满"));
            emit handshakeFinished(false, QStringLiteral("denied"));
        } else {
            // 没有收到 DENY 就断了：典型是旧版本对端（如 v9）先发的 CHALLENGE 版本号
            // 不符，本端 Session 判流损坏并断开；也可能对端退出 / 网络断。
            // 绝不能报成「口令不正确」—— 用户会去反复核对口令，而真正要做的是更新版本。
            emit logMessage(QStringLiteral(
                "对方在握手完成前断开了连接：可能两端版本不一致，或对方已退出（已停止自动重连）"));
            emit statusMessage(tr("对方在握手完成前断开了连接：可能两端版本不一致，请更新到同一版本"));
            emit handshakeFinished(false, QStringLiteral("disconnected"));
        }
        emit stateChanged();
    });

    connect(socket, &QTcpSocket::connected, this, [this, host, port]() {
        emit logMessage(QStringLiteral("正在验证口令…"));
        if (authClient_)
            authClient_->start();
    });

    connect(socket, &QAbstractSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError) {
        // 只结算「当前这条连接」的错误。旧 socket 在 teardown() 之后不是立刻销毁的
        //（Session 走 deleteLater），它迟到的错误会打进新一轮尝试 —— 而那时
        // handshakeReported_ 已被 connectTo() 复位，于是新连接被误判成失败；
        // 等真握手成功时又会被 handshakeReported_ 挡在门外，画面永远不来。
        if (!isCurrentSocket(session_, socket))
            return;

        if (!handshakeReported_) {
            handshakeReported_ = true;
            ready_             = false;
            const QString error = socket->errorString();
            const QString hint  = connectionHint(socket->error());
            // 日志留 Qt 原文（排障要看），界面给一句能照着做的话。
            emit logMessage(hint.isEmpty()
                                ? QStringLiteral("连接失败：%1").arg(error)
                                : QStringLiteral("连接失败：%1 —— %2").arg(error, hint));
            emit statusMessage(hint.isEmpty() ? tr("连接失败") : hint);
            emit stateChanged();
            emit handshakeFinished(false, error);
        }
        // 无论失败在握手前还是握手后（对端进程没了），都排一次重连；
        // 是不是真的要连由 scheduleReconnect 内部按开关 / 用户意图决定。
        scheduleReconnect();
    });

    // 对端断开（或把我们踢了）时复位界面，不要停留在「接收中」的假象里。
    //
    // 必须判归属，理由与上面的 errorOccurred 同源：teardown() 只是把旧 Session 交给
    // deleteLater，旧 socket 那时**仍连着**；等它被回收时，QTcpSocket 的析构会
    // **同步**发一次 disconnected。不判归属的话，这条「上一次连接的临终信号」会把
    // teardown() 刚建好的**新**连接拆掉 —— 表现为连着时点【重连】画面一闪就断。
    connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
        if (!isCurrentSocket(session_, socket))
            return;
        onSocketDisconnected();
    });

    emit logMessage(QStringLiteral("正在连接 %1:%2 …").arg(host).arg(port));
    emit statusMessage(tr("连接中…"));

    socket->connectToHost(host, port);
}

void ClientConnection::teardown()
{
    ready_             = false;
    handshakeReported_ = true;  // 本次尝试已结算，旧 socket 迟到的错误不再冒泡到界面

    // 心跳只属于「连接存续期间」。注意**不**在这里停 reconnectTimer_ ——
    // 断线清理紧接着就要靠它排下一次重连。
    if (heartbeatTimer_)
        heartbeatTimer_->stop();

    // 文件通道随控制会话一起拆掉（不排重连）。
    if (fileReconnectTimer_)
        fileReconnectTimer_->stop();
    if (fileAuthTimeout_)
        fileAuthTimeout_->stop();
    dropFileChannel();
    fileTicket_.clear();
    fileReconnectAttempt_ = 0;
    fileChannelEverReady_ = false;

    if (hasToken_) {
        hasToken_ = false;
        emit tokenChanged(false);
    }
    tokenRequested_ = false;  // 新会话重新申请，别被上一次的状态卡住
    tokenRetryCooldown_.invalidate();

    // 屏列表属于「这条连接的那台机器」：换一台 / 重连之后必须当没收到过，
    // 否则条上【屏幕】会拿上一台的列表去显示（数量对不上时直接崩在越界上）。
    hasScreenList_ = false;
    screenList_    = lanrdp::ScreenList();
    pendingScreenSelect_ = -1;

    // 远程光标叠层属于「这条连接的那台机器」，断连即收起（位置 / 形状都不该留着）。
    emit cursorReset();

    // v11：遮挡遮罩也属于「这条连接的那台机器」，断连即撤掉（不能停在一句
    // 「对方已开启隐私遮挡」上，让人以为对方还盖着黑布）。
    if (peerCurtained_) {
        peerCurtained_ = false;
        emit curtainChanged(false);
    }

    // 发送器绑定在文件通道的 session 上；必须先中止并解绑（文件通道已在上方 drop）。
    if (fileQueue_) {
        fileQueue_->abort();          // 换一台机器后，上一批没发完的文件不该继续发过去
        fileQueue_->setSession(nullptr);   // 解绑即销毁旧 FileSender
    }
    if (fileReceiver_)
        fileReceiver_->abort();       // 断连时正在收的那半截：丢掉，别留骗人的残file
    if (decoder_) {
        // 先停线程（quit + wait），再析构。wait() 不可省 ——
        // 解码线程里持有 MFT，且它的 COM 引用要在该线程内撤销。
        decoder_->stop();
        delete decoder_;
        decoder_ = nullptr;
    }
    decoderUnavailable_ = false;
    decoderOpenFailures_ = 0;
    lastDecoderRebuildMs_ = 0;   // 新连接不受上一次连接的重建间隔影响
    if (authClient_) {
        authClient_->deleteLater();
        authClient_ = nullptr;
    }
    if (session_) {
        session_->deleteLater();
        session_ = nullptr;
    }

    // 界面侧收口：按钮可用性 + 剪贴板目标（会话没了要退回被控端的令牌持有者）。
    emit stateChanged();
}

void ClientConnection::disconnectNow()
{
    userInitiatedDisconnect_ = true;
    cancelReconnect();  // 停退避 + 清零计数（用户点断开就得真的停，不能又连回来）

    // 优雅关闭：先让对端也收到断开（被控端据此释放令牌、停推画面）。
    if (session_ && session_->socket()
        && session_->socket()->state() != QAbstractSocket::UnconnectedState) {
        session_->socket()->disconnectFromHost();
    }

    const bool wasReady = ready_;
    teardown();
    emit connectionLost();
    if (wasReady)
        emit statusMessage(tr("连接已断开"));
}

// 【重连】按钮。与「用户重新点一次【新连接…】」的区别只在于参数从哪来 ——
// 这里用**记下来的那一份**（`connectTo` 会自动 cancelReconnect + 清 userInitiatedDisconnect_ +
// 重置 attemptTimer_），所以不需要另写一套重试逻辑。
void ClientConnection::reconnectNow()
{
    if (lastHost_.isEmpty())
        return;   // 从没连过（新建的空对象），没有参数可用

    emit logMessage(QStringLiteral("手动重连 %1:%2 …").arg(lastHost_).arg(lastPort_));
    connectTo(lastHost_, lastPort_, lastPassword_);
}

// 断线统一收口：结算 → 拆内核 → 通知界面复位。
// 只在「确实有一条活连接在跑」时用于 onSocketDisconnected / 心跳判死；
// disconnectNow 走自己的分支（它要额外做优雅关闭与停退避）。
void ClientConnection::onSocketDisconnected()
{
    // 主动断开由 disconnectNow() 自己收口。它调 disconnectFromHost() 时若发送队列
    // 是空的，Qt 会**同步**发 disconnected —— 不挡这一下，同一次点击里会 teardown
    // 两遍、connectionLost 发两遍（上层按「一格里断了一次」处理，重复通知没意义）。
    if (userInitiatedDisconnect_)
        return;

    if (!handshakeReported_ && !ready_) {
        // 还没握手就断了：让命令行 / 界面知道这次连接没成
        handshakeReported_ = true;
        emit logMessage(QStringLiteral("连接已断开"));
        emit statusMessage(tr("连接失败"));
        emit handshakeFinished(false, QStringLiteral("disconnected"));
    } else if (ready_) {
        emit logMessage(QStringLiteral("与对方的连接已断开"));
    }

    const bool wasReady = ready_;
    teardown();
    emit connectionLost();
    if (wasReady)
        emit statusMessage(tr("连接已断开"));

    // 清理完之后再排重连（用户主动断开会在这里被抑制）
    scheduleReconnect();
}

// ---------------------------------------------------------------------------
// 令牌 / 输入 / 文件
// ---------------------------------------------------------------------------

void ClientConnection::requestToken()
{
    // 已有请求在途 / 刚被拒还在冷却时不再发（幂等）：输入事件逐条来，
    // 未持令牌时每条都会走到这里；不设这两道闩就会一帧一条 TokenReq 刷屏，
    // 被控端每条都要回一帧 TokenRelease 并记日志。对端解锁不会主动告知，
    // 所以冷却结束后仍保留「点一下重试」的入口。
    if (!session_ || !ready_ || hasToken_ || tokenRequested_ || tokenCooldownActive())
        return;
    tokenRequested_ = true;
    session_->sendFrame(static_cast<std::uint8_t>(FrameType::TokenReq));
}

void ClientConnection::releaseToken()
{
    if (!hasToken_)
        return;
    hasToken_ = false;
    emit tokenChanged(false);
    if (session_ && ready_)
        session_->sendFrame(static_cast<std::uint8_t>(FrameType::TokenRelease));
    emit logMessage(QStringLiteral("已让出操作权，其他控制端可以接手"));
}

void ClientConnection::sendInput(const InputEvent &event, bool force)
{
    if (!session_ || !ready_)
        return;

    // `force` 的语义只有一条：**跳过键鼠总开关**（命令行 / 程序化自测用）。
    // 它**不**跳过令牌门控 —— 那是 4 控 1 的公平性依据，自测路径也不该绕开。
    if (!force && !inputEnabled_)
        return;

    // 释放类事件（KeyUp / 鼠标抬起）额外跳过**令牌门控**。
    //
    // 为什么必须这样：旧逻辑里未持令牌的事件会转成 `requestToken()` 然后**被丢弃**。
    // 对「抬起」来说这等于**永远补不上** —— 发起方以为自己已经松手，远端那个键
    // 却永久按下（按住 Ctrl 时对方整机基本不可用）。
    // 安全上无害：最坏只是让远端松掉一个本就没按下的键（不构成越权操作）。
    if (isReleaseEvent(event)) {
        session_->sendFrame(static_cast<std::uint8_t>(FrameType::InputEvent),
                            encodeInputEvent(event));
        emit inputSent(static_cast<int>(event.kind));
        return;
    }

    // 令牌门控：未持有时不发输入，先请求令牌。
    // 非鼠标移动的事件（按键 / 点按）也会走到这里，那是「用操作本身去申请令牌」的入口。
    if (!hasToken_) {
        requestToken();
        return;
    }

    session_->sendFrame(static_cast<std::uint8_t>(FrameType::InputEvent), encodeInputEvent(event));
    emit inputSent(static_cast<int>(event.kind));
}

bool ClientConnection::sendText(const QString &text)
{
    if (!session_ || !ready_)
        return false;

    const QByteArray payload = encodeInputText(text);
    if (payload.isEmpty())
        return false;   // 空串或超过上限（encodeInputText 的契约）

    // 文本直送也是键鼠输入：总开关关着就不发，与普通按键同一道闸。
    if (!inputEnabled_) {
        emit logMessage(QStringLiteral("键鼠控制未开启，文字没有发送"));
        return false;
    }

    if (!hasToken_) {
        requestToken();
        emit logMessage(QStringLiteral("发送文字需要操作权：已申请，取得后再发送"));
        return false;
    }

    session_->sendFrame(static_cast<std::uint8_t>(FrameType::InputText), payload);
    emit logMessage(QStringLiteral("已向对方发送 %1 个字").arg(text.size()));
    return true;
}

void ClientConnection::bindFileQueue()
{
    if (!fileQueue_)
        return;
    // 协议 v9：发送队列绑定到**文件通道**会话（未就绪时不绑，由调用方前置检查）。
    fileQueue_->setSession(fileSession_);   // 内部会把上一批没发完的清掉
}

quint32 ClientConnection::nextTransferId() const
{
    return fileQueue_ ? fileQueue_->nextTransferId() : 0;
}

void ClientConnection::setReceiveDir(const QString &dir)
{
    if (dir.isEmpty())
        return;
    receiveDir_ = dir;
    if (fileReceiver_)
        fileReceiver_->setDownloadDir(receiveDir_);
}

QString ClientConnection::receiveDir() const
{
    return receiveDir_;
}

// 被控端往本端发文件时用。惰性建：只连不传的场景不必占着一个接收器。
void ClientConnection::ensureFileReceiver()
{
    if (fileReceiver_) {
        fileReceiver_->setDownloadDir(receiveDir_);
        return;
    }

    fileReceiver_ = new FileReceiver(receiveDir_, this);

    // ⚠️ 只转发，不在这里写剪贴板：`QClipboard` 只能在 GUI 线程碰，
    // 而且「凑批」的状态在 ClipboardSync 里（上层负责把它接上）。
    connect(fileReceiver_, &FileReceiver::started, this,
            [this](FileReceiver::Source, const QString &name, quint64 total) {
                emit fileReceiveStarted(name, total);
            });
    connect(fileReceiver_, &FileReceiver::progress, this,
            [this](FileReceiver::Source, quint64 received, quint64 total) {
                emit fileReceiveProgress(received, total);
            });
    connect(fileReceiver_, &FileReceiver::finished, this,
            [this](bool ok, const QString &path, const QString &message) {
                emit fileReceived(ok, path, message);
            });

    // v11：本端（控制端）作为接收方的终态回执，经当前文件通道发给被控端。
    // 只回给属于这条控制会话的来源（Source 在本端是 session_ 控制会话指针）。
    connect(fileReceiver_, &FileReceiver::resultReady, this,
            [this](FileReceiver::Source from, std::uint32_t transferId, bool ok,
                   const QString &reason) {
                if (!fileSession_ || !fileReady_ || from != session_)
                    return;
                FileResult result;
                result.transferId = transferId;
                result.ok         = ok;
                result.reason     = reason;
                fileSession_->sendFrame(static_cast<std::uint8_t>(FrameType::FileResult),
                                        encodeFileResult(result));
            });
}

bool ClientConnection::selectScreen(int index)
{
    // 未握手就发等于对着空气发请求（对端还没建会话，帧会被丢弃）。
    if (!session_ || !ready_)
        return false;
    if (index < 0 || index >= kMaxScreens)
        return false;

    // 选屏改的是被控端全局状态（所有人的画面一起切走），和输入 / 剪贴板
    // 一样要持操作权。本地先拦：不发必然被拒的帧，并顺手申请（点画面取权同一体验）。
    if (!hasToken_) {
        requestToken();
        emit logMessage(QStringLiteral("切换屏幕需要操作权：已申请，取得后再选"));
        return false;
    }

    const QByteArray payload = encodeScreenSelect(static_cast<quint8>(index));
    if (payload.isEmpty())
        return false;

    pendingScreenSelect_ = index;
    session_->sendFrame(static_cast<std::uint8_t>(FrameType::ScreenSelect), payload);
    emit logMessage(QStringLiteral("请求切换到第 %1 块屏").arg(index + 1));
    return true;
}

bool ClientConnection::sendFile(const QString &path)
{
    return sendFiles(QStringList{path});
}

bool ClientConnection::sendFiles(const QStringList &paths)
{
    if (paths.isEmpty())
        return false;
    if (!session_ || !ready_)
        return false;
    // 协议 v9：文件只走文件通道；文件通道还未就绪（刚连上 / 刚断开正在重连）时拒发。
    if (!fileChannelReady()) {
        emit logMessage(QStringLiteral("文件通道尚未就绪，请稍后重试"));
        return false;
    }

    bindFileQueue();
    return fileQueue_->enqueue(paths);
}

bool ClientConnection::sendClipboardFiles(const QStringList &paths)
{
    if (paths.isEmpty())
        return false;
    if (!session_ || !ready_) {
        emit logMessage(QStringLiteral("剪贴板里的文件没有发出去：当前没有连接"));
        return false;
    }
    if (!fileChannelReady()) {
        emit logMessage(QStringLiteral("文件通道尚未就绪，请稍后重试"));
        return false;
    }

    bindFileQueue();

    // 清单一帧 + 逐个文件都在队列里发（「一份失败即整批放弃」的语义只在那一处）。
    // ⚠️ 失败原因由队列自己写（超上限 / 名字非法 / 通道不可用各一句）——
    // 这里再补一句「通道不可用」会把真正的原因顶掉。
    return fileQueue_->enqueueClipboardBatch(paths);
}

void ClientConnection::cancelFileSend()
{
    if (fileQueue_)
        fileQueue_->cancel();
}

bool ClientConnection::sendingFiles() const
{
    return fileQueue_ && fileQueue_->busy();
}

void ClientConnection::setSendRateLimitBytesPerSecond(quint64 bytesPerSec)
{
    if (fileQueue_)
        fileQueue_->setRateLimitBytesPerSecond(bytesPerSec);
}

// ---------------------------------------------------------------------------
// 文件通道（协议 v9）：第二条 TCP，控制端发起，绑定到当前控制会话的票据
// ---------------------------------------------------------------------------

void ClientConnection::maybeOpenFileChannel()
{
    if (!ready_ || !session_ || fileTicket_.isEmpty() || fileSession_
        || lastHost_.isEmpty() || lastPort_ == 0)
        return;

    if (fileReconnectTimer_)
        fileReconnectTimer_->stop();

    auto *socket = new QTcpSocket(this);
    // 与主连接同规矩：局域网直连绝不走系统代理。
    socket->setProxy(QNetworkProxy::NoProxy);

    Session   *fs   = new Session(socket, this);
    AuthClient *auth = new AuthClient(fs, lastPassword_, this);
    fileSession_     = fs;
    fileAuthClient_  = auth;
    fileReady_       = false;

    if (fileAuthTimeout_)
        fileAuthTimeout_->start(kFileAuthTimeoutMs);

    // 所有回调都以 fs 归属守卫：drop 之后旧 socket / 旧 AuthClient 的迟到信号
    // 绝不能把新一轮连接拆掉（与主连接 isCurrentSocket 同一条教训）。
    connect(fs, &Session::frameReceived, this, [this, fs](const Frame &frame) {
        if (fileSession_ != fs)
            return;
        handleFileFrame(frame);
    });
    connect(fs, &Session::disconnected, this, [this, fs]() {
        if (fileSession_ != fs)
            return;
        emit logMessage(QStringLiteral("文件通道已断开"));
        dropFileChannel();
        scheduleFileReconnect();
    });
    connect(auth, &AuthClient::succeeded, this, [this, fs]() {
        if (fileSession_ != fs)
            return;
        if (fileAuthTimeout_)
            fileAuthTimeout_->stop();
        fileReady_            = true;
        fileChannelEverReady_ = true;
        fileReconnectAttempt_ = 0;
        if (fileQueue_)
            fileQueue_->setSession(fs);
        emit logMessage(QStringLiteral("文件通道已就绪"));
        emit fileChannelChanged(true);
        emit stateChanged();
    });
    connect(auth, &AuthClient::failed, this, [this, fs]() {
        if (fileSession_ != fs)
            return;
        emit logMessage(QStringLiteral("文件通道握手失败，稍后重试"));
        dropFileChannel();
        scheduleFileReconnect();
    });
    connect(socket, &QTcpSocket::connected, this, [this, fs, auth]() {
        if (fileSession_ != fs)
            return;
        auth->start(encodeFileChannelHello(fileTicket_));
    });
    connect(socket, &QAbstractSocket::errorOccurred, this,
            [this, fs](QAbstractSocket::SocketError) {
                if (fileSession_ != fs)
                    return;
                emit logMessage(QStringLiteral("文件通道连接失败：%1")
                                    .arg(fs->socket() ? fs->socket()->errorString() : QString()));
                dropFileChannel();
                scheduleFileReconnect();
            });

    socket->connectToHost(lastHost_, lastPort_);
}

void ClientConnection::onFileAuthTimeout()
{
    if (!fileSession_ || fileReady_)
        return;
    emit logMessage(QStringLiteral("文件通道握手超时，稍后重试"));
    dropFileChannel();
    scheduleFileReconnect();
}

void ClientConnection::onFileReconnectTimeout()
{
    if (!ready_ || userInitiatedDisconnect_ || !autoReconnect_ || authRejected_ || !session_)
        return;
    if (fileSession_)
        return;
    maybeOpenFileChannel();
}

void ClientConnection::dropFileChannel()
{
    if (fileAuthTimeout_)
        fileAuthTimeout_->stop();
    fileReady_ = false;

    // 文件通道没了：在途发送中止、入站半截文件丢弃（控制连接与令牌不受影响）。
    if (fileQueue_) {
        fileQueue_->abort();
        fileQueue_->setSession(nullptr);
    }
    if (fileReceiver_)
        fileReceiver_->abort();

    if (fileAuthClient_) {
        fileAuthClient_->deleteLater();
        fileAuthClient_ = nullptr;
    }
    if (fileSession_) {
        Session *fs = fileSession_;
        fileSession_ = nullptr;   // 先清指针：迟到信号一律被归属守卫挡下
        if (fs->socket() && fs->socket()->state() != QAbstractSocket::UnconnectedState)
            fs->socket()->disconnectFromHost();
        fs->deleteLater();
    }

    if (fileChannelEverReady_) {
        fileChannelEverReady_ = false;
        emit fileChannelChanged(false);
    }
}

void ClientConnection::scheduleFileReconnect()
{
    if (!ready_ || userInitiatedDisconnect_ || !autoReconnect_ || authRejected_
        || lastHost_.isEmpty() || fileTicket_.isEmpty() || !session_)
        return;
    if (!fileReconnectTimer_ || fileReconnectTimer_->isActive() || fileSession_)
        return;

    // 1 → 2 → 4 → 8 → 10 s 封顶（与主连接退避分开，避免文件故障刷屏）
    const int shift = std::min(fileReconnectAttempt_, 4);
    const int delay = std::min(fileReconnectBaseDelayMs_ << shift, kFileReconnectMaxDelayMs);
    ++fileReconnectAttempt_;

    fileReconnectTimer_->start(delay);
    emit logMessage(QStringLiteral("文件通道已断开，%1 ms 后重连…（第 %2 次）")
                        .arg(delay)
                        .arg(fileReconnectAttempt_));
}

void ClientConnection::handleFileFrame(const Frame &frame)
{
    if (!fileSession_ || !fileReady_)
        return;

    const auto type = frame.type;

    // 剪贴板文件清单与文件同在文件通道上 ⇒ 同一条 TCP 保序（清单必先于 FILE_HEADER）。
    if (type == static_cast<std::uint8_t>(FrameType::ClipboardFiles)) {
        emit clipboardReceived(frame);
        return;
    }

    // v11：FILE_RESULT —— 对端对我方发出文件的回执。回执可能在令牌被收回之后
    // 才到（发完那一刻还持着），所以不过 hasToken_ 门，直接交给发送队列按
    // transferId 对账（不匹配 / 已收场自然忽略）。
    if (type == static_cast<std::uint8_t>(FrameType::FileResult)) {
        const auto result = decodeFileResult(frame.payload);
        if (result && fileQueue_)
            fileQueue_->onResult(*result);
        return;
    }

    // 文件（被控端 → 本端）：只有**本端持着操作权**时才收。
    // `hasToken_` 就是同一道门 —— 只是看着画面的人不该有办法往本机硬盘写文件。
    // FILE_CANCEL 也走这里（协议 v9 补上转发：对端取消时立刻清理半截文件）。
    if (type == static_cast<std::uint8_t>(FrameType::FileHeader)
        || type == static_cast<std::uint8_t>(FrameType::FileChunk)
        || type == static_cast<std::uint8_t>(FrameType::FileEnd)
        || type == static_cast<std::uint8_t>(FrameType::FileCancel)) {
        if (!hasToken_)
            return;
        ensureFileReceiver();
        if (fileReceiver_)
            fileReceiver_->onFrame(session_, frame);   // Source = 控制会话（清理口径不变）
        return;
    }

    // 其他帧忽略（角色隔离：文件通道只承载文件相关帧）。
}

// ---------------------------------------------------------------------------
// 收帧总入口
// ---------------------------------------------------------------------------

void ClientConnection::handleFrame(const Frame &frame)
{
    // 拆机会话用的是 deleteLater()，它真正销毁之前，socket 读缓冲里剩下的数据
    // 仍会被 Session 解析出来并补发 frameReceived。连接已经没了，这些迟到帧
    // 只会造成污染：TokenGrant 把 hasToken_ 翻成 true，ClipboardText 往本地
    // 剪贴板写字。所以先看会话在不在、这次连接还算不算数。
    if (!session_ || !ready_)
        return;

    const auto type = frame.type;

    // 心跳：只当作「对端还活着」的凭据 —— `Session` 收到任何字节都会刷新计时，
    // 这里什么都不用做。**不回帧**：两端各自都有定时器在发心跳，回一帧纯属多余；
    // 而两端都「收到就回」会形成无限乒乓，把轻量心跳变成帧风暴
    //（实测 42 s 收到 5.6 万帧；当时 socket 读还在 GUI 线程上，那一个线程的 CPU 从 35% 涨到 82%）。
    if (type == static_cast<std::uint8_t>(FrameType::Heartbeat))
        return;

    // 输入令牌
    if (type == static_cast<std::uint8_t>(FrameType::TokenGrant)) {
        tokenRequested_ = false;
        tokenRetryCooldown_.invalidate();
        if (!hasToken_) {
            hasToken_ = true;
            emit tokenChanged(true);
            emit logMessage(QStringLiteral("已获得操作权，可以操作对方电脑"));
        }
        return;
    }
    if (type == static_cast<std::uint8_t>(FrameType::TokenRelease)) {
        // 两种来源都会到这里：
        //  1) 本端正持着操作权 —— 被控端收回（机主收回 / 遮挡锁定 / 空闲自动让出）；
        //  2) 本端没持操作权、但有一笔申请在途 —— 被控端拒绝了这笔申请（已锁定，
        //     或已有其他控制端持有）。协议里的 TokenRelease 不带原因，控制端分不出
        //     是哪种拒绝；不给提示的话用户只看到操作没反应，原因全在被控端日志里。
        if (hasToken_) {
            hasToken_ = false;
            emit tokenChanged(false);
            emit logMessage(QStringLiteral("操作权已被对方收回（机主收回或空闲自动让出）"));
        } else if (tokenRequested_) {
            emit logMessage(QStringLiteral("操作权申请被拒：对方已锁定操作，或正有其他人操作"));
            emit tokenRequestRejected();
        }
        tokenRequested_ = false;
        // 无论「被收回」还是「申请被拒」，都先冷却一小段：否则紧接着的每个按键 /
        // 鼠标事件都会立刻再发 TokenReq（被拒时形成申请→拒→申请的死循环）。
        tokenRetryCooldown_.start();
        return;
    }

    // 协议 v9：文件通道票据（控制通道鉴权成功后由被控端下发一次）。
    // 收到后另起第二条 TCP（文件通道）并在那边完成口令握手 + 票据绑定。
    if (type == static_cast<std::uint8_t>(FrameType::FileChannelTicket)) {
        if (frame.payload.size() != static_cast<qsizetype>(kFileChannelTicketSize))
            return;   // 非法长度忽略
        fileTicket_ = frame.payload;
        maybeOpenFileChannel();
        return;
    }

    // 协议 v9：文件相关帧（剪贴板文件清单 + FILE_*）只允许走文件通道。
    // 控制通道收到一律忽略，防止对端/中间人不经绑定把文件帧塞进控制连接。
    if (isFileRelatedFrame(type))
        return;

    // 剪贴板文本 —— 交给上层的同步器处理（文件清单走文件通道，见 handleFileFrame）
    if (type == static_cast<std::uint8_t>(FrameType::ClipboardText)) {
        emit clipboardReceived(frame);
        return;
    }

    // 音频（v4）。⚠️ 这一对分支**不得**碰 `rxFrames_` / `rxBytes_`
    //（那是画面统计口径），也不得影响令牌与解码器状态 —— 音频是并列的第二链路。
    if (type == static_cast<std::uint8_t>(FrameType::AudioConfig)) {
        const auto format = decodeAudioConfig(frame.payload);
        if (!format)
            return;   // 坏帧静默丢弃
        hasAudioFormat_ = true;
        audioFormat_    = *format;
        emit audioConfigReceived(*format);
        return;
    }
    if (type == static_cast<std::uint8_t>(FrameType::AudioData)) {
        // 有配置帧就要求 PCM 是整帧的整数倍（非整帧会让播放端的字节队列永久错位）。
        const auto chunk = decodeAudioData(frame.payload, hasAudioFormat_ ? &audioFormat_ : nullptr);
        if (!chunk)
            return;
        emit audioDataReceived(chunk->tsMs, chunk->pcm);
        return;
    }

    // 多屏（v5）：这里是**状态**，被控端说了算 —— 本端只缓存 + 通知界面。
    // 坏载荷静默丢弃：一块屏都列不出来不值得把整条连接断掉，界面保持原样即可。
    if (type == static_cast<std::uint8_t>(FrameType::ScreenList)) {
        const auto list = decodeScreenList(frame.payload);
        if (!list)
            return;
        screenList_    = *list;
        hasScreenList_ = true;
        // 选屏请求的答复就是下一份屏列表：current 落到请求的那块 = 已生效；
        // 没落到 ⇒ 被拒（最常见是操作权刚好被收回；也可能那块屏已不可用）。
        if (pendingScreenSelect_ >= 0) {
            const int wanted = pendingScreenSelect_;
            pendingScreenSelect_ = -1;
            if (wanted >= screenList_.screens.size()
                || int(screenList_.current) != wanted) {
                emit logMessage(QStringLiteral("切换屏幕未生效：需要操作权，或该屏已不可用"));
                emit screenSelectRejected();
            }
        }
        emit screenListChanged(screenList_);
        return;
    }

    // 隐私遮挡状态（v11）：被控端开启 / 解除遮挡时广播；坏载荷静默丢弃。
    // 重复收到同一状态不重复发信号（幂等）。
    if (type == static_cast<std::uint8_t>(FrameType::ScreenCurtain)) {
        const auto on = decodeScreenCurtain(frame.payload);
        if (!on)
            return;
        if (peerCurtained_ == *on)
            return;
        peerCurtained_ = *on;
        emit curtainChanged(*on);
        return;
    }

    // 远端光标（v8）：位置与形状都是「被控端状态」，坏载荷静默丢弃。
    if (type == static_cast<std::uint8_t>(FrameType::CursorPos)) {
        const auto pos = decodeCursorPos(frame.payload);
        if (!pos)
            return;
        emit cursorPosChanged(pos->visible, pos->nx, pos->ny);
        return;
    }
    if (type == static_cast<std::uint8_t>(FrameType::CursorShape)) {
        const auto shape = decodeCursorShape(frame.payload);
        if (!shape)
            return;
        emit cursorShapeChanged(*shape);
        return;
    }

    if (type == static_cast<std::uint8_t>(FrameType::ScreenFrameRaw)) {
        const QImage image = decodeRawFrame(frame.payload);
        if (image.isNull())
            return;

        ++rxFrames_;
        rxBytes_ += static_cast<quint64>(frame.payload.size());
        // 裸帧路径没有解码器，图就是原尺寸 —— 真尺寸 = 图尺寸
        emit frameReady(image, static_cast<qint64>(frame.payload.size()), image.size());
        return;
    }

    if (type != static_cast<std::uint8_t>(FrameType::ScreenFrameH264))
        return;
    if (decoderUnavailable_)
        return;

    const auto h264 = decodeH264Frame(frame.payload);
    if (!h264)
        return;

    // 解码器曾开失败过：只在**关键帧**上重试。理由 ——
    // · 一次性闩锁会让瞬态失败变成永久黑屏（系统临时没资源、别的程序占着解码器）；
    // · 但每帧都重试会白烧 CPU（每帧建一次注定失败的 MFT）。
    // 关键帧自带 SPS/PPS，是重建解码器最自然的时机。
    if (!decoder_ && decoderOpenFailures_ > 0 && !h264->keyframe)
        return;

    const int frameW = static_cast<int>(h264->width);
    const int frameH = static_cast<int>(h264->height);

    // 分辨率变了或首次收到 H.264 时（重）建解码线程。
    // 解码跑在专属线程里 —— 那个线程自己也拿着一个已 open 的 MFT，
    // 尺寸变化只能靠「停掉旧线程 + 起新线程」来切换（同步 MFT 不能跨线程搬运）。
    const bool sizeMismatch = decoder_ && (decoder_->width() != frameW || decoder_->height() != frameH);

    if (sizeMismatch) {
        // ⚠️ 尺寸来自**对端数据**，可以被逐帧翻转；而重建是同步重操作（停 + 删 + 起 +
        // 等 MFT 就绪，全在 UI 线程，几十毫秒）。逐帧重建＝对端一个廉价 DoS。
        // 所以不立刻重建：只在**关键帧**上应用新尺寸（关键帧自带 SPS/PPS，本就该开启
        // 一个新序列），并叠一个**最小重建间隔**兜底 —— 关键帧标记同样来自线上，
        // 只靠它挡不住「每帧都标关键帧」。
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        const bool   apply = h264->keyframe
                           && (nowMs - lastDecoderRebuildMs_) >= decoderRebuildIntervalMs_;
        if (!apply)
            return;   // 尺寸与本机解码器不符的这一帧：解码只会得到尺寸错乱的图，直接丢
    }

    if (decoder_ && sizeMismatch) {
        decoder_->stop();
        delete decoder_;
        decoder_ = nullptr;
    }
    if (!decoder_) {
        auto *worker = new DecoderWorker(frameW, frameH, this);
        // 新（重建）的解码线程要接上当前的显示预算。分辨率变化时会走到这里
        // （上面把旧 worker 停掉删掉了），所以不必在别处补。
        worker->setOutputSize(displayBudget_);

        // 产出：把图交给上层渲染。QImage 隐式共享，跨线程按值传递安全
        // （深拷贝只在真被改写时才发生）。这个槽在 UI 线程执行（worker 的 QObject
        // 亲和性在创建它的线程），恰好就是渲染要的地方。
        //
        // 字节数按**本次投递的那一帧**算：解码异步，一次投递可能产出 0..N 张，
        // 沿用 「每产出一张就加一次该帧 payload 字节」的口径（统计口径不变）。
        connect(worker, &DecoderWorker::frameDecoded, this,
                [this](const QImage &image, const QSize &sourceSize) {
                    ++rxFrames_;
                    rxBytes_ += static_cast<quint64>(pendingFrameBytes_);
                    emit frameReady(image, pendingFrameBytes_, sourceSize);
                });
        connect(worker, &DecoderWorker::decodeFailed, this, [this](const QString &message) {
            emit logMessage(QStringLiteral("画面解码失败：%1").arg(message));
        });

        worker->start();
        if (!worker->waitReady()) {
            // 首帧同步等一次：开 MFT 最多几十毫秒，不值得为它把收帧做成异步状态机。
            emit logMessage(QStringLiteral("画面解码器启动失败（第 %1 次）：%2")
                                .arg(decoderOpenFailures_ + 1)
                                .arg(worker->lastError()));
            worker->stop();
            delete worker;
            // 连续失败到上限才判「本机不可用」，此前允许在后续关键帧上再试。
            if (++decoderOpenFailures_ >= kMaxDecoderOpenFailures) {
                decoderUnavailable_ = true;
                emit logMessage(QStringLiteral("本机无法解码画面，后续画面将无法显示"));
            }
            return;
        }
        decoderOpenFailures_ = 0;   // 成功即清零
        decoder_ = worker;
        lastDecoderRebuildMs_ = QDateTime::currentMSecsSinceEpoch();  // 节流的时间基准
        emit logMessage(QStringLiteral("画面解码就绪（%1）").arg(decoder_->decoderName()));
    }

    // 本帧的字节数记下来供 frameDecoded 回调使用（见上面的口径说明）。
    pendingFrameBytes_ = static_cast<qint64>(frame.payload.size());

    // 投递一帧。`decode()` 内部是**线程安全入队**（互斥量 + 条件变量），
    // 解码在那个专属线程里跑 —— 这里只是把 QByteArray 压进队列（隐式共享，不深拷贝）。
    //
    // ⚠️ 别改成 `QMetaObject::invokeMethod(decoder_, "decode", Qt::QueuedConnection, …)`：
    // DecoderWorker 是 QThread 子类，它的 QObject 亲和性在**创建它的线程**（这里 = UI 线程），
    // 那个队列事件会投到 UI 线程的事件循环里 —— 解码又回到 UI 线程，且静默生效。
    // DecoderWorker 刻意用显式队列就是为了把这条路堵死（详见其头文件注释）。
    decoder_->decode(h264->bitstream, h264->keyframe);
}

// ---------------------------------------------------------------------------
// 心跳 + 断线自动重连（控制端侧）
// ---------------------------------------------------------------------------

bool ClientConnection::reconnectPending() const
{
    return reconnectTimer_ && reconnectTimer_->isActive();
}

void ClientConnection::cancelReconnect()
{
    if (reconnectTimer_)
        reconnectTimer_->stop();
    reconnectAttempt_ = 0;
    // 关了自动重连 / 用户断开：文件通道的退避重连也一起停。
    if (fileReconnectTimer_)
        fileReconnectTimer_->stop();
    fileReconnectAttempt_ = 0;
}

// 显示预算（窗口中央区尺寸）-> 解码输出尺寸上限框。
// 下发走 `DecoderWorker::setOutputSize()` —— 它内部是**线程安全入队**，
// 不可以改用 `invokeMethod` 投递（那会投到本条连接所在的 UI 线程）。
// 解码器是惰性创建的，所以在它还不存在时只记值；存在则立刻下发（窗口 resize 走这条）。
void ClientConnection::setDisplayBudget(const QSize &size)
{
    if (displayBudget_ == size)
        return;
    displayBudget_ = size;
    if (decoder_)
        decoder_->setOutputSize(size);
}

// 死链判定：对端静默超过了阈值。静默的计时起点分两种 —— 见头文件说明。
bool ClientConnection::isDeadLink(bool hasReceived, qint64 msSinceLastRx,
                                  qint64 attemptElapsedMs, qint64 deadTimeoutMs)
{
    return hasReceived ? (msSinceLastRx > deadTimeoutMs)
                       : (attemptElapsedMs > deadTimeoutMs);
}

bool ClientConnection::isCurrentSocket(const Session *session, const QAbstractSocket *socket)
{
    return session && socket && session->socket() == socket;
}

// 3 s 一次：发一帧心跳（让对方知道我们还在），并检查对方是否还在。
void ClientConnection::onHeartbeatTick()
{
    if (!session_)
        return;

    QTcpSocket *sock = session_->socket();
    if (!sock || sock->state() != QAbstractSocket::ConnectedState)
        return;  // 没连上（正在退避 / 已断开）就没什么可发、也没什么可判

    session_->sendFrame(static_cast<std::uint8_t>(FrameType::Heartbeat));

    // 判死口径（都要「静默」满 10 s）：
    // ① 收过字节：10 s 没收到对端任何数据 —— Wi-Fi 掉了 / 对端进程被强杀；
    // ② 一帧未收（重连中，TCP 连上了却等不到握手响应）—— 对端卡死在半开连接上。
    // ② 的计时起点是「本次尝试开始」，不能拿 msSinceLastRx() 去比：那时它还是
    // 「从未收到」哨兵，会让刚连上的连接在**首个** tick（3 s）就被判死。
    if (!isDeadLink(session_->hasReceived(), session_->msSinceLastRx(),
                    attemptTimer_.elapsed(), kClientDeadTimeoutMs))
        return;

    emit logMessage(ready_
                        ? QStringLiteral("与被控端失联超过 %1 秒，主动断开连接")
                              .arg(kClientDeadTimeoutMs / 1000)
                        : QStringLiteral("重连后 %1 秒内没等到握手响应，判定对端无响应")
                              .arg(kClientDeadTimeoutMs / 1000));

    // 用 abort() 而不是 disconnectFromHost()：对方已经死了/卡住了，等它回 FIN
    // 只会把我们卡在 ClosingState —— 既不发 disconnected，也重连不了。
    sock->abort();

    const bool wasReady = ready_;
    teardown();
    emit connectionLost();
    if (wasReady)
        emit statusMessage(tr("连接已断开"));

    scheduleReconnect();
}

// 排一次重连：退避 1 → 2 → 4 → 8 → 16 → 30 s 封顶，成功后由握手回调清零。
// 连续 maxReconnectAttempts_ 次仍失败就停下（见函数内），等用户点【重连】。
// 幂等 —— 一次断线可能同时触发 errorOccurred 与 disconnected，只排一次。
void ClientConnection::scheduleReconnect()
{
    if (userInitiatedDisconnect_ || !autoReconnect_ || authRejected_ || lastHost_.isEmpty())
        return;
    if (reconnectPending())
        return;

    // 连续失败到上限就停手：无限重试既不会更聪明，也只会每 30 s 刷一屏日志。
    // 用户仍可点【重连】—— 那走 connectTo()，会把计数清零重新开始。
    if (maxReconnectAttempts_ > 0 && reconnectAttempt_ >= maxReconnectAttempts_) {
        const QString msg = QStringLiteral(
            "自动重连已停止：已连续尝试 %1 次仍未成功，请检查网络后点【重连】")
            .arg(reconnectAttempt_);
        emit logMessage(msg);
        emit statusMessage(tr("自动重连已停止（%1 次仍未成功），请检查网络后点【重连】")
                               .arg(reconnectAttempt_));
        emit stateChanged();
        return;
    }

    const int shift   = std::min(reconnectAttempt_, 5);  // ×1,2,4,8,16,32
    const int delayMs = std::min(reconnectBaseDelayMs_ << shift, kReconnectMaxDelayMs);
    ++reconnectAttempt_;

    reconnectTimer_->start(delayMs);
    emit stateChanged();  // 重连待命期间把【断开】放出来（用户的中止入口）

    const QString msg = QStringLiteral("连接已断开，%1 秒后重连…（第 %2 次）")
                            .arg(delayMs / 1000)
                            .arg(reconnectAttempt_);
    emit logMessage(msg);
    emit statusMessage(msg);
}

void ClientConnection::onReconnectTimeout()
{
    // authRejected_ 也在这里挡一道：定时器可能在拒绝到达之前就排上了，
    // 光靠 scheduleReconnect 的早退不够。
    if (userInitiatedDisconnect_ || !autoReconnect_ || authRejected_)
        return;

    emit logMessage(QStringLiteral("正在重连 %1:%2 …（第 %3 次）")
                        .arg(lastHost_)
                        .arg(lastPort_)
                        .arg(reconnectAttempt_));
    // keepBackoff=true：**保留**退避计数，让下一轮的延迟真的往上涨
    //（connectTo 只在「用户发起」时清零；握手成功后也会归零）。
    connectTo(lastHost_, lastPort_, lastPassword_, /*keepBackoff=*/true);
}

double ClientConnection::decodeMs() const
{
    // 裸帧路径没有解码器（画面是现成的 ARGB），此时「解码耗时」这项读数没有意义，
    // 一并报 -1 让上层直接省掉那一行，而不是显示一个 0.0。
    return decoder_ ? decoder_->averageDecodeMs() : -1.0;
}

int ClientConnection::rttMs() const
{
    if (!session_)
        return -1;
    // 直接问内核，不做缓存：这个读数只有 HUD 每秒取一次，多一层缓存就多一处
    // 能与真实值不同步的地方（而它恰恰是用来判断「现在卡不卡」的）。
    return queryTcpRttMs(session_->socket()->socketDescriptor());
}

} // namespace lanrdp
