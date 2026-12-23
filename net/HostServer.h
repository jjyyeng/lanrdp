#pragma once

#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QString>
#include <QVector>

#include <functional>

#include "net/AuthBackoff.h"

class QTcpServer;
class QTimer;

namespace lanrdp {

class Session;

// 被控端监听器：accept 每条入站连接 -> 建立 Session -> 跑鉴权握手。
// 通过者进入 sessions_（向这些会话推送画面）。
//
// 登录失败退避：认证比对失败的来源会被按 IP 记账，未到点的新连接
// 在 onNewConnection() 里**直接回绝、连 Session 都不建**。
class HostServer : public QObject
{
    Q_OBJECT

public:
    explicit HostServer(QString password, QObject *parent = nullptr);

    // port 传 0 表示由系统分配临时端口（测试用）。
    //
    // 已监听时：请求的端口/地址与当前**一致**就当作幂等成功；**不一致**则先停掉旧的
    // 再按新参数监听 —— 否则调用方（改了端口后重新监听）以为换了端口，实际仍在旧端口上，
    // 表现为「旧端口还能连、新端口连不上」，极易被误判成防火墙问题。
    bool listen(quint16 port, const QHostAddress &address = QHostAddress::Any);
    void stop();

    bool    isListening() const;
    quint16 port() const;

    // 已鉴权会话数上限（默认 4）。超出后新的鉴权请求在回 OK 前被拒。
    void setMaxClients(int max) { maxClients_ = max; }
    int  maxClients() const { return maxClients_; }

    // 未认证连接（已 accept、握手未出结论）的上限。
    //
    // 默认自动跟随 = 2 × maxClients；显式 set 则覆盖。超限的连接**直接断开**：
    // 不建 Session、不发 DENY、也**不**计入失败退避 —— 它与「口令错」「满员」是三种
    // 不同语义，混在一起会让上层把扫描流量统计成「有人输错口令」。
    //
    // 为什么必须有这道门：未认证会话既不在 sessions_（心跳判死只遍历池子，看不见它），
    // 也不占 maxClients_ 名额（那只数已认证的）⇒ 对端只要连着不说话，就能一直堆。
    void setMaxPendingAuth(int max) { maxPendingAuthOverride_ = max; }
    int  maxPendingAuth() const
    {
        return maxPendingAuthOverride_ > 0 ? maxPendingAuthOverride_ : 2 * maxClients_;
    }

    // 握手超时（默认 10000 ms，与客户端判「连上却没握手」的阈值对齐）：
    // 连接建立后这么久还不出结论就 abort。与上限配合 —— 上限挡住瞬时洪峰，
    // 超时负责把「连上不说话」的僵尸放掉，两者缺一都还能被慢速堆积打穿。
    static constexpr int kDefaultHandshakeTimeoutMs = 10000;

    void setHandshakeTimeoutMs(int ms) { handshakeTimeoutMs_ = ms; }
    int  handshakeTimeoutMs() const { return handshakeTimeoutMs_; }

    // 当前「已 accept、握手未出结论」的连接数（诊断与测试用）。
    int pendingAuthCount() const { return pendingAuth_.size(); }

    // 入站来源过滤：只受理「本机某块网卡所在子网内」的对端（回环一律放行）。
    //
    // 拦在 accept 之后、退避判定之前 —— 这类连接不该进来，也**不该**记进失败退避：
    // 那不是「有人在猜口令」，把它算进去只会让扫描流量污染退避表。
    // 传一个空的 function 即恢复默认策略（`isPeerAllowed` 对着当场的本机子网算）。
    // 测试用它注入「全拒」以覆盖拒绝分支 —— 否则那条分支只能靠换一台机器才能走到。
    void setPeerFilter(std::function<bool(const QHostAddress &)> filter);

    QVector<Session *> sessions() const { return sessions_; }

    // ---- 文件通道（协议 v9）----
    // 每个已鉴权控制会话最多绑定一条文件通道（第二条 TCP，同一监听端口）。
    // 文件会话**不**进入 sessions_：不计入 maxClients_ 名额，也不接收画面/音频扇出。
    //
    // 查询：控制会话 -> 当前绑定的文件会话（没有则 nullptr；仅本线程用）。
    Session *fileSessionFor(Session *controlSession) const;
    // 当前在线文件通道条数。
    int fileChannelCount() const;

    // 踢出控制端。dropClient 按**会话 id** 断开指定会话（id 不在池中则安全 no-op）；
    // dropAllClients 断开全部但**保持监听**，之后新控制端仍可接入。
    void dropClient(quint64 sessionId);
    void dropAllClients();

    // 心跳与死链判定。
    // heartbeatIntervalMs —— 多久给每个会话发一次 Heartbeat（默认 3000）；
    // deadTimeoutMs —— 多久没收到该会话的任何字节就判死并踢掉（默认 10000）。
    // ⚠️ 只有 `heartbeatIntervalMs` 必须在 `listen()` **之前**设置（它在 listen 成功时被
    // 写进心跳定时器的 interval）；`deadTimeoutMs` 是**每拍现读**的 ⇒ listen 之后改同样生效。
    // 测试里会压成 50 / 150 ms，所以做成可配置而不是写死常量。
    static constexpr int kDefaultHeartbeatIntervalMs = 3000;
    static constexpr int kDefaultDeadTimeoutMs      = 10000;

    void setHeartbeatIntervalMs(int ms) { heartbeatIntervalMs_ = ms; }
    int  heartbeatIntervalMs() const { return heartbeatIntervalMs_; }
    void setDeadTimeoutMs(int ms) { deadTimeoutMs_ = ms; }
    int  deadTimeoutMs() const { return deadTimeoutMs_; }

    // 登录失败退避配置（参数与时间源都可注入，详见 AuthBackoff）。
    // 测试里把 base/cap/窗口压到毫秒级，不真等 15 分钟。
    void setBackoffConfig(const AuthBackoff::Config &config) { backoff_ = AuthBackoff(config); }
    const AuthBackoff &backoff() const { return backoff_; }

signals:
    void listening(quint16 port);
    // listen() 失败时给出**可行动**的原因（端口被占用时直接说清「换个端口 / 关掉占用者」）。
    // 单看 QTcpServer::errorString() 只会说 "The address is already in use"，用户不知道该关谁。
    void listenFailed(quint16 port, const QString &reason);
    void clientAuthenticated(lanrdp::Session *session);
    void clientRejected(lanrdp::Session *session);
    void clientDisconnected(lanrdp::Session *session);
    // 文件通道绑定成功 / 断开 / 被拒。控制会话断开导致的级联关闭也发 fileChannelClosed
    // （在控制会话被回收之前同步发出，此时 controlSession 仍有效）。
    void fileChannelReady(lanrdp::Session *fileSession, lanrdp::Session *controlSession);
    void fileChannelClosed(lanrdp::Session *fileSession, lanrdp::Session *controlSession);
    void fileChannelRejected(lanrdp::Session *session);
    // 新连接因失败退避被直接挡下（尚未建 Session）。waitMs = 还需等多久。
    void connectionThrottled(const QString &sourceIp, qint64 waitMs);
    // 新连接来自本机任何局域网之外（VPN / 热点 / 别的网段），已直接断开。
    void peerOutsideLan(const QString &sourceIp);

private slots:
    void onNewConnection();
    void onHeartbeatTick();

private:
    // 会话离开池的唯一出口：移出 sessions_ + 发 clientDisconnected + deleteLater。
    // 幂等——重复调用不会重复发信号。
    // 若该会话是控制会话且绑定了文件通道：先同步 emit fileChannelClosed 并关闭文件
    // 通道（文件会话的 socket / Session 随之回收），再走原有控制会话清理。
    void removeSession(Session *session);

    // 文件通道会话离开的唯一出口（幂等）：解绑 -> emit fileChannelClosed -> deleteLater。
    // 绝不 emit clientDisconnected、不动 sessions_。
    void removeFileSession(Session *session);

    // 按会话指针踢人。只给**本线程内部**用（心跳判死、批量断开）：
    // 池里的指针本来就由本类持有，不存在 ABA。对外一律走按 id 的 dropClient。
    void dropSession(Session *session);

    // 判死专用：直接 abort，不等对端 FIN。
    // 对端已经不回字节了，`disconnectFromHost` 会卡在 ClosingState 等 TCP 重传
    // 超时（Windows 默认十几秒）才真正回收，期间一直占着 maxClients_ 名额。
    // 对外踢人（dropClient）仍走优雅断开 —— 那种场景对端还活着，值得让它收到 FIN。
    void abortSession(Session *session);

    QTcpServer       *server_ = nullptr;
    QTimer           *heartbeatTimer_ = nullptr;
    QString           password_;
    QVector<Session *> sessions_;
    // 已 accept、握手未出结论的会话。只在 onNewConnection 里加入，
    // 由 removeSession / 认证成功两条路径移出（覆盖拒绝、超时、断线全部结局）。
    // 文件通道在绑定前的握手阶段同样计入这里（受同一上限与超时约束）。
    QVector<Session *> pendingAuth_;

    // ---- 文件通道映射（协议 v9）----
    // 票据表：ticket -> 控制会话；反向表用于控制会话离开时清票。
    QHash<QByteArray, Session *> ticketOwner_;
    QHash<Session *, QByteArray> ownerTicket_;
    // 控制会话 <-> 文件会话（最多一对一）。
    QHash<Session *, Session *> fileOfControl_;
    QHash<Session *, Session *> controlOfFile_;
    int               maxClients_ = 4;
    int               maxPendingAuthOverride_ = 0;   // 0 = 自动（2 × maxClients）
    int               handshakeTimeoutMs_ = kDefaultHandshakeTimeoutMs;
    int               heartbeatIntervalMs_ = kDefaultHeartbeatIntervalMs;
    int               deadTimeoutMs_       = kDefaultDeadTimeoutMs;
    AuthBackoff       backoff_;
    // 空 = 用 isPeerAllowed 对着当场的本机子网判（见 setPeerFilter）
    std::function<bool(const QHostAddress &)> peerFilter_;
    bool acceptsPeer(const QHostAddress &peer) const;
};

} // namespace lanrdp
