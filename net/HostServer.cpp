#include "net/HostServer.h"

#include "common/I18n.h"
#include "common/LanAddresses.h"
#include "net/Auth.h"
#include "net/Session.h"
#include "protocol/FileChannel.h"

#include <QDateTime>
#include <QAbstractSocket>
#include <QCoreApplication>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <utility>

namespace {

// 退避分桶键 = 源 IP 的规范字符串。
//
// ⚠️ 直接 `peerAddress().toString()` 在双栈监听下会给出 IPv4-mapped 形式
// （实测 `::ffff:127.0.0.1` 而不是 `127.0.0.1`）—— 分桶本身仍自洽，但日志/界面
// 可读性差，且「同一台机器的 v4 与 v6 连接」会变成两个不同的桶。
// 这里统一归一化：能转成 IPv4（含 mapped 形式）就转，转不了才保留 v6 原文。
QString sourceIpKey(const QHostAddress &address)
{
    if (address.isNull())
        return {};
    // 注意不能用 isIPv4() 做判据：它对 `::ffff:a.b.c.d` 返回 false，
    // 而那正是双栈监听下最常出现的形式。
    bool             ok = false;
    const quint32    v4 = address.toIPv4Address(&ok);
    if (ok)
        return QHostAddress(v4).toString();
    return address.toString();
}

// 把「监听失败」翻译成一句用户能照着做的话。
//
// AddressInUseError 是最常见的一种：光印 errorString() 只会说
// "The address is already in use"，用户既不知道是谁占的，也不知道该干什么。
QString listenFailureReason(QTcpServer *server, quint16 port)
{
    if (server->serverError() == QAbstractSocket::AddressInUseError) {
        return QCoreApplication::translate("lanrdp",
                   "端口 %1 已被占用：另一个程序（或本程序的另一个实例）正在使用它。"
                   "请换一个端口，或先关掉占用该端口的程序。")
            .arg(port);
    }
    return QCoreApplication::translate("lanrdp",
               "监听端口 %1 失败：%2")
        .arg(port)
        .arg(server->errorString());
}

// 被退避挡下的连接：回一帧 HANDSHAKE_DENY 后断开。
//
// 不能「写完帧立刻 close」：客户端连上就会发它的握手请求，而此刻这条连接还
// 一个字节都没读过。若直接关闭，那份请求会打在已关闭的套接字上 —— 内核回一个
// RST，而 RST 会把对端刚收到的 DENY 一并作废，客户端只报「远端关闭了连接」，
// 看不出是限流（这正是本函数存在的唯一理由）。
// 做法：等到对端数据（readyRead）先把它读干净，再回 DENY、再关；对端若一声
// 不发（端口扫描），由宽限定时器兜底，不把连接一直晾着。
constexpr int kThrottleRejectGraceMs = 200;

void rejectThrottledConnection(QTcpSocket *socket)
{
    // 回收交给 disconnected 信号 —— 不能自己 deleteLater：QTcpSocket 的关闭是
    // 异步的（要等写缓冲排空才真正关闭），提前析构会把没发出去的 DENY 一起丢掉。
    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);

    auto *grace = new QTimer(socket);   // parent = socket：随连接一并回收
    grace->setSingleShot(true);
    grace->setInterval(kThrottleRejectGraceMs);

    // 收尾只做一次 —— 拿「定时器是否还在跑」当标志（readyRead 与超时都会进来）。
    auto finish = [socket, grace]() {
        if (!grace->isActive())
            return;
        grace->stop();
        socket->readAll();                 // 读空对端残留字节，杜绝 close 触发 RST
        lanrdp::Frame deny;
        deny.type = static_cast<std::uint8_t>(lanrdp::FrameType::HandshakeDeny);
        socket->write(deny.serialize());
        socket->disconnectFromHost();      // 等出站帧写完再真正关闭
    };

    QObject::connect(grace, &QTimer::timeout, socket, finish);
    QObject::connect(socket, &QTcpSocket::readyRead, socket, finish);
    grace->start();
}

} // namespace

namespace lanrdp {

HostServer::HostServer(QString password, QObject *parent)
    : QObject(parent)
    , password_(std::move(password))
{
}

bool HostServer::listen(quint16 port, const QHostAddress &address)
{
    if (!server_) {
        server_ = new QTcpServer(this);
        connect(server_, &QTcpServer::newConnection, this, &HostServer::onNewConnection);
    }

    if (server_->isListening()) {
        // 已经监听：只有请求的端口/地址与当前**完全一致**时才当作幂等成功（重复调用
        // listen(同参数) 是有意的容错）。不一致就必须先停再起 —— 否则调用方改了端口
        // 却仍在旧端口上监听，表现为「旧端口还能连、新端口连不上」。
        const bool samePort = (port == 0 || port == server_->serverPort());
        // 把 QHostAddress::Any 单独认一下：Any 与 serverAddress() 可能给出
        // 语义相同但 protocol 字段不同的值（Any 是「任意协议」，AnyIPv4 是 0.0.0.0），
        // 直接比会误判成「换了地址」而多一次无谓的重绑定。
        const bool sameAddr = address.isNull() || address == QHostAddress::Any
                              || address == server_->serverAddress();
        if (samePort && sameAddr)
            return true;

        if (heartbeatTimer_)
            heartbeatTimer_->stop();   // 换端口期间先别发心跳
        server_->close();
    }

    if (!server_->listen(address, port)) {
        emit listenFailed(port, listenFailureReason(server_, port));
        // 换端口失败时，上面已经关掉了旧监听 —— 但已建立的会话不受影响（关的是
        // 监听套接字，不是那些连接），它们仍在收画面。可心跳刚被停掉了，死链就
        // 再没人判，于是一条早已断掉的连接会一直占着名额。还有会话在就把它续上。
        if (!sessions_.isEmpty() && heartbeatTimer_)
            heartbeatTimer_->start();
        return false;
    }

    // 一个统一的 3 s 心跳定时器（不是每会话一个 —— 会话数上限 4，
    // 统一遍历更省事，也不会随连接数增长堆定时器）。
    if (!heartbeatTimer_) {
        heartbeatTimer_ = new QTimer(this);
        connect(heartbeatTimer_, &QTimer::timeout, this, &HostServer::onHeartbeatTick);
    }
    heartbeatTimer_->setInterval(heartbeatIntervalMs_);
    heartbeatTimer_->start();

    emit listening(server_->serverPort());
    return true;
}

void HostServer::stop()
{
    if (heartbeatTimer_)
        heartbeatTimer_->stop();   // 停监听就别再发心跳了
    if (server_ && server_->isListening())
        server_->close();
}

// 给每个会话发一帧心跳，顺手把「久无音信」的会话判死踢掉。
// 判死依据是「收到任何字节」而不只是「收到心跳帧」——对端在推画面却不理心跳
// 这种半死状态，也会因为画面帧持续到达而被视为活着（这是有意的）。
void HostServer::onHeartbeatTick()
{
    const QVector<Session *> snapshot = sessions_;  // dropSession 会改 sessions_
    for (Session *s : snapshot) {
        if (!sessions_.contains(s))  // 同一轮里已被前面的清理带走了
            continue;

        s->sendFrame(static_cast<std::uint8_t>(FrameType::Heartbeat));

        if (s->msSinceLastRx() > deadTimeoutMs_)
            abortSession(s);
    }
}

bool HostServer::isListening() const
{
    return server_ && server_->isListening();
}

void HostServer::setPeerFilter(std::function<bool(const QHostAddress &)> filter)
{
    peerFilter_ = std::move(filter);
}

// 没有注入过滤器时，按**当场**的本机子网算 —— 不缓存。
//
// 缓存下来的话，插拔网线 / 换 Wi-Fi / DHCP 换地址之后判据就过期了，而症状是
// 「同屋的机器忽然连不上」，排查方向会完全跑偏。每个连接枚举一次网卡，
// 一次几十微秒，连接本身是稀罕事件，值这个价。
bool HostServer::acceptsPeer(const QHostAddress &peer) const
{
    if (peerFilter_)
        return peerFilter_(peer);
    return isPeerAllowed(peer, localSubnets());
}

// 踢出单个控制端（对外接口）。按 **id** 而不是指针查池：调用方手里的可能是
// 一份早先的快照，那条会话可能已经释放、地址又被新连接复用（ABA）——
// 拿指针来查会踢错人，拿 id 来查最多是 no-op。
void HostServer::dropClient(quint64 sessionId)
{
    for (Session *s : sessions_) {
        if (s->id() == sessionId) {
            dropSession(s);
            return;
        }
    }
    // 不在池中：安全 no-op
}

// 优先走优雅断开（disconnectFromHost），让对端收到 FIN；
// 已经处于断开态的会话直接清理，避免 disconnectFromHost 不触发 disconnected 而留在池中。
void HostServer::dropSession(Session *session)
{
    if (!session || !sessions_.contains(session))
        return;

    QTcpSocket *sock = session->socket();
    if (!sock || sock->state() == QAbstractSocket::UnconnectedState) {
        removeSession(session);
        return;
    }
    sock->disconnectFromHost();
}

// 判死专用：立刻关闭，不等对端回 FIN。
//
// 与 dropSession 的区别只在「等不等排空」：判死的对端已经不回任何字节了，
// disconnectFromHost 会把会话挂在 ClosingState 直到 TCP 重传超时（Windows 默认
// 十几秒），这段时间它还占着 maxClients_ 名额，而且下一拍心跳会再判死一次。
// 控制端侧的同场景（ClientConnection::onHeartbeatTick）就是这么做的。
void HostServer::abortSession(Session *session)
{
    if (!session || !sessions_.contains(session))
        return;

    QTcpSocket *sock = session->socket();
    if (!sock || sock->state() == QAbstractSocket::UnconnectedState) {
        removeSession(session);
        return;
    }

    // abort 会立刻关闭并（在 connected 态下）同步发出 disconnected，
    // 由 Session::onDisconnected -> 本类的 removeSession 完成回收。
    // 后面再兜一次：万一当时已不在可发信号的态，abort 什么都不发，
    // 死会话就会永远留在池里。removeSession 幂等，多来一次是 no-op。
    sock->abort();
    if (sessions_.contains(session))
        removeSession(session);
}

void HostServer::dropAllClients()
{
    const QVector<Session *> snapshot = sessions_;  // dropSession 会改 sessions_
    for (Session *s : snapshot)
        dropSession(s);
}

// 会话离开池的**唯一出口**，且**无条件回收**。
// · 曾在池中 -> 发 clientDisconnected（保持「重复调用只发一次」的幂等语义）；
// · 不在池中 -> 不发信号，但**仍然 deleteLater**。
// 被判拒的会话从未入池，若在这里早返回，它就会永久泄漏（socket 已断，Session 还在）。
// 重复 deleteLater 是 Qt 明确支持的（第二次为 no-op），所以多路径命中不会双删。
void HostServer::removeSession(Session *session)
{
    if (!session)
        return;

    // 不论认证成功还是中途断开 / 超时 / 被拒，会话离开时一定把 pending 记账清掉。
    pendingAuth_.removeAll(session);

    // 票据随控制会话失效：控制端掉线后旧票据不能再用（文件通道重连必须走新会话）。
    const QByteArray ticket = ownerTicket_.take(session);
    if (!ticket.isEmpty())
        ticketOwner_.remove(ticket);

    // 控制会话离开 → 级联关闭它的文件通道。
    // ⚠️ 必须在 emit clientDisconnected / deleteLater 之前做：fileChannelClosed 的
    // 接收方（HostController）还要拿 control 指针做 abort / 清理，此刻它仍有效。
    Session *file = fileOfControl_.take(session);
    if (file) {
        controlOfFile_.remove(file);
        emit fileChannelClosed(file, session);
        const bool connected = file->socket()
                               && file->socket()->state() != QAbstractSocket::UnconnectedState;
        if (connected) {
            // 等 disconnected 信号回收；此时两只映射都已擦除，removeFileSession 不会再发信号。
            file->socket()->disconnectFromHost();
        } else {
            removeFileSession(file);
        }
    }

    if (sessions_.removeAll(session) > 0)
        emit clientDisconnected(session);
    session->deleteLater();
}

// 文件通道会话离开（对端断开 / 控制断开级联 / 未绑定即失败）。幂等。
// 绝不 emit clientDisconnected、不动 sessions_ —— 文件通道故障只影响文件本身。
void HostServer::removeFileSession(Session *session)
{
    if (!session)
        return;

    pendingAuth_.removeAll(session);

    Session *owner = nullptr;
    const auto it = controlOfFile_.find(session);
    if (it != controlOfFile_.end()) {
        owner = it.value();
        controlOfFile_.erase(it);
        if (owner)
            fileOfControl_.remove(owner);
    }

    if (owner)
        emit fileChannelClosed(session, owner);

    session->deleteLater();
}

Session *HostServer::fileSessionFor(Session *controlSession) const
{
    if (!controlSession)
        return nullptr;
    const auto it = fileOfControl_.constFind(controlSession);
    return it == fileOfControl_.constEnd() ? nullptr : it.value();
}

int HostServer::fileChannelCount() const
{
    return static_cast<int>(controlOfFile_.size());
}

quint16 HostServer::port() const
{
    return server_ ? server_->serverPort() : 0;
}

void HostServer::onNewConnection()
{
    while (server_->hasPendingConnections()) {
        QTcpSocket *socket = server_->nextPendingConnection();

        // 来源过滤：只受理本机某块网卡所在子网内的对端。
        //
        // 为什么在**这里**而不是鉴权里：监听地址是 0.0.0.0，VPN / 热点 / 虚拟机桥接
        // 上的对端与局域网对端在协议上毫无区别，能分辨的只有来源地址。放在最前面，
        // 既省掉一次握手往返，也不会给「连上不说话」的扫描留半个连接。
        //
        // 也不记进失败退避：这不是「有人在猜口令」，把扫描流量算进退避表只会让
        // 真正的失败计数失去意义。
        if (!acceptsPeer(socket->peerAddress())) {
            // abort 后必须自己 deleteLater —— 它还是 QTcpServer 的子对象。
            emit peerOutsideLan(sourceIpKey(socket->peerAddress()));
            socket->abort();
            socket->deleteLater();
            continue;
        }

        // 登录失败退避：**在新连接建立时就拦**。
        //
        // 为什么必须在这里、而不是在握手失败时把当前连接挂起来等：
        // 攻击者「断线重连」是零成本的，挂在旧连接上的惩罚等于不存在。
        //
        // 也刻意**不建 Session、不发 clientRejected** —— 这不是「认证被拒」，
        // 而是「根本不受理」；两者语义不同，混在一起会让上层把扫描流量
        // 统计成「有人口令输错了」。
        const QString sourceIp = sourceIpKey(socket->peerAddress());
        const qint64  nowMs    = QDateTime::currentMSecsSinceEpoch();
        if (!backoff_.isAllowed(sourceIp, nowMs)) {
            const qint64 waitMs = backoff_.remainingDelayMs(sourceIp, nowMs);
            emit connectionThrottled(sourceIp, waitMs);

            // 这条路径没有 Session，直接对裸 socket 收尾（为什么不能立刻 close
            // 见 rejectThrottledConnection 的函数头注释）。
            rejectThrottledConnection(socket);
            continue;
        }

        // 未认证连接上限：已 accept、握手未出结论的连接数超了就直接掐。
        //
        // 为什么不回 DENY 帧：这不是「认证结论」，回 DENY 会让上层把它统计成
        // 「口令错 / 满员」；而且此时连 Session 都没建，没有发帧的通道。
        // 也不计入退避 —— 上限挡的是瞬时洪峰，退避罚的是「口令猜错」，两者语义不同。
        if (pendingAuth_.size() >= maxPendingAuth()) {
            socket->abort();          // 立刻断，不留半开连接
            socket->deleteLater();    // 它还是 QTcpServer 的子对象，自己不会回收
            continue;
        }

        Session *session = new Session(socket, this);
        // 握手期间只许小帧：未认证连接不该能按 32 MiB 声明把接收缓冲撑起来。
        // 鉴权通过后在 authenticated 回调里放开回协议总上限。
        session->setMaxIncomingPayload(kMaxPreAuthPayloadLen);
        pendingAuth_.append(session);

        // 每个 Session 配一个握手器；握手器随 Session 一起销毁。
        AuthServer *auth = new AuthServer(password_, session);
        auth->setTimeoutMs(handshakeTimeoutMs_);

        // 协议 v9：HANDSHAKE_REQ 载荷决定角色（空 = 控制通道；33 B = 文件通道）。
        // 文件角色必须绑定到一条在线控制会话的票据上；票据不对 / 角色非法 /
        // 已有在线文件通道一律按 Binding 拒绝（不消耗控制端名额）。
        auth->setHelloValidator([this](const QByteArray &payload) {
            const auto hello = decodeHandshakeHello(payload);
            if (!hello)
                return false;
            if (hello->role == HandshakeHello::Role::Control)
                return true;

            const auto it = ticketOwner_.constFind(hello->ticket);
            if (it == ticketOwner_.constEnd())
                return false;
            Session *owner = it.value();
            if (!owner || !sessions_.contains(owner))
                return false;
            if (fileOfControl_.contains(owner))
                return false;   // 同一控制会话同时只允许一条文件通道
            return true;
        });

        // 满员拒绝：控制通道在口令正确后、回 OK 之前拦截。
        // 文件通道不占 maxClients_ 名额（绑定条件已在 helloValidator 里判过）。
        // ⚠️ 这条路径**不记账到退避** —— 否则攻击者用错误口令刷满名额
        // 就能把机主自己锁在门外（把限流变成 DoS 工具）。
        auth->setAcceptGuard([this, auth] {
            const auto hello = decodeHandshakeHello(auth->helloPayload());
            if (hello && hello->role == HandshakeHello::Role::File)
                return true;
            return sessions_.size() < maxClients_;
        });

        auth->attach(session);

        connect(auth, &AuthServer::authenticated, this, [this, auth](Session *s) {
            // 握手已出结论：不再算「未认证」，腾出 pending 名额。
            pendingAuth_.removeAll(s);
            // 握手阶段的小帧限制到此为止：之后是正常的画面 / 文件 / 音频帧。
            s->setMaxIncomingPayload(kMaxPayloadLen);
            // 认证成功即清零该来源的失败计数（同 IP 的下一次尝试不再受罚）。
            backoff_.noteSuccess(s->socket() ? sourceIpKey(s->socket()->peerAddress())
                                             : QString());

            const auto hello = decodeHandshakeHello(auth->helloPayload());
            if (hello && hello->role == HandshakeHello::Role::File) {
                // 绑定文件通道：再次核对票据与 owner（正常已被 helloValidator 挡住，
                // 这里防「校验与绑定之间控制会话刚好离开」的竞态）。
                const auto it = ticketOwner_.constFind(hello->ticket);
                Session *owner = (it == ticketOwner_.constEnd()) ? nullptr : it.value();
                if (!owner || !sessions_.contains(owner) || fileOfControl_.contains(owner)) {
                    emit fileChannelRejected(s);
                    if (s->socket())
                        s->socket()->disconnectFromHost();
                    return;
                }
                fileOfControl_.insert(owner, s);
                controlOfFile_.insert(s, owner);
                // ⚠️ 绝不把文件会话加入 sessions_（不计名额、不进画面/音频扇出）。
                emit fileChannelReady(s, owner);
                return;
            }

            // 去重：即便 AuthServer 的闩被绕过，同一会话也绝不入池两次 ——
            // 入池两次会让它独占名额，且上层每接一次收帧 lambda 就多注入一次输入。
            if (sessions_.contains(s))
                return;
            sessions_.append(s);

            // 控制通道鉴权成功：下发一张 32 B 随机票据，供本会话的文件通道绑定。
            const QByteArray ticket = auth::makeNonce();
            ticketOwner_.insert(ticket, s);
            ownerTicket_.insert(s, ticket);
            s->sendFrame(static_cast<std::uint8_t>(FrameType::FileChannelTicket), ticket);

            emit clientAuthenticated(s);
        });

        connect(auth, &AuthServer::rejected, this,
                [this, auth](Session *s, AuthServer::RejectReason reason) {
            // 只有「口令比对失败」才记账。满员被拒的原因现在由 AuthServer 显式告知
            // （acceptGuard 返回 false → Capacity），不再靠「池子还没满」反推 ——
            // 满员时来的错口令以前会被误判成容量拒绝，一笔失败都不记。
            if (reason == AuthServer::RejectReason::Password && s->socket())
                backoff_.noteFailure(sourceIpKey(s->socket()->peerAddress()),
                                     QDateTime::currentMSecsSinceEpoch());
            // 非空 HANDSHAKE_REQ 载荷 = 文件通道尝试：只报 fileChannelRejected，
            // 不触发 clientRejected（否则 UI 会把文件通道故障显示成「口令错误/已满」）。
            if (auth->helloPayload().isEmpty())
                emit clientRejected(s);
            else
                emit fileChannelRejected(s);
            // 口令错误 / 被拒：回 DENY 后立即断开，不占用监听资源。
            if (s->socket())
                s->socket()->disconnectFromHost();
        });

        connect(session, &Session::disconnected, this, [this, session]() {
            if (controlOfFile_.contains(session))
                removeFileSession(session);
            else
                removeSession(session);
        });
    }
}

} // namespace lanrdp
