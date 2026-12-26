#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>

#include <functional>

#include "net/Session.h"  // moc 需要完整类型（信号携带 Session*）

class QTimer;

namespace lanrdp {

namespace auth {

// nonce 长度（字节）。挑战-响应的挑战值固定这么长。
constexpr int kNonceSize = 32;

// 口令 KDF（PBKDF2-HMAC-SHA256）迭代次数（协议 v10）。
// 实测本机 Release：10 万次约 120 ms（握手超时 10 s，空间很宽）；
// 同时每次错误握手服务端也要付这份计算，别随意调大（有 pendingAuth 上限 +
// 10 s 超时 + 按源 IP 退避兜底）。改它必须同步升协议版本（两端同换）。
constexpr int kKdfIterations = 100000;

// 口令 -> sha256 原始摘要（固定 32 字节）。
QByteArray hashPassword(const QString &password);

// 生成一个 32 字节 nonce。来源是操作系统熵源（QRandomGenerator::system()），
// 不是 global() 的伪随机流 —— 后者在多进程同种子时会撞。
// 每个连接、每一轮都必须重新生成，否则重放防护形同虚设。
QByteArray makeNonce();

// 计算挑战响应（协议 v10）：
//   key      = PBKDF2-HMAC-SHA256(口令 UTF-8, salt = nonce, kKdfIterations, 32)
//   response = HMAC-SHA256(key, message = nonce)
// 离线穷举每猜一个口令要付 N 次迭代；salt 取本次 nonce ⇒ 挑战帧格式不变。
// ⚠️ 算法/迭代次数属于协议：改动必须升 kVersion（否则新旧端会表现为「口令不对」）。
QByteArray computeResponse(const QString &password, const QByteArray &nonce);

// 校验响应（定长摘要逐字节异或的常量时间实现，与 verifyRequest 同构）。
bool verifyResponse(const QByteArray &response, const QString &expectedPassword,
                    const QByteArray &nonce);

// 校验 HANDSHAKE_REQ 的载荷是否匹配期望口令（定长摘要比对的常量时间实现）。
// 保留用于兼容/测试；现行协议已改为挑战-响应，线上不再传摘要。
bool verifyRequest(const QByteArray &requestPayload, const QString &expectedPassword);

} // namespace auth

// 服务端侧握手（挑战-响应）：挂在一条 Session 上，**主动发** HANDSHAKE_CHALLENGE
// （32 B nonce），收到 HANDSHAKE_RESPONSE 后比对，回 HANDSHAKE_OK / HANDSHAKE_DENY。
//
// 为什么是服务端先发：客户端「先发」时，它必须先拿出口令去算点东西，
// 那个东西就是可重放的通行证（旧协议发 sha256 摘要，嗅探者原样重发即可登录）。
// 改成服务端先给一次性 nonce 后，线上任何与口令相关的字节**都只对这一次连接有效**。
class AuthServer : public QObject
{
    Q_OBJECT

public:
    // 拒绝原因：显式传给上层，不再让上层靠「池子现在满没满」反推 ——
    // 满员那一刻来一条错口令会被误判成容量拒绝，从而不记入失败退避。
    enum class RejectReason
    {
        Password,   // 口令比对失败
        Capacity,   // 口令正确，但容量等接受条件不满足（满员）
        Binding,    // 口令正确，但 HANDSHAKE_REQ 载荷（文件角色/票据）不被接受（协议 v9）
    };

    explicit AuthServer(QString password, QObject *parent = nullptr);

    void attach(Session *session);
    Session *session() const { return session_; }

    // 收到的 HANDSHAKE_REQ 载荷（协议 v9：空 = 控制通道，33 B = 文件通道）。
    // 未收到过时为空。供上层（HostServer）在 authenticated 回调里解析角色与票据。
    const QByteArray &helloPayload() const { return helloPayload_; }

    // 接受条件：鉴权通过（口令正确）后、回 HANDSHAKE_OK 之前再问一次。
    // 返回 false 时按拒绝处理（回 DENY + emit rejected），用于满员等容量控制。
    // 未设置时一律接受。
    using AcceptGuard = std::function<bool()>;
    void setAcceptGuard(AcceptGuard guard) { acceptGuard_ = std::move(guard); }

    // 载荷校验（协议 v9）：在口令通过之后、acceptGuard 之前问一次。
    // 返回 false -> 回 DENY 并 emit rejected(..., Binding)，且**不**调用 acceptGuard。
    // 上层用它解析 HANDSHAKE_REQ 载荷（文件角色 + 票据绑定控制会话）。
    // 未设置时一律接受（旧控制通道行为不变）。
    using HelloValidator = std::function<bool(const QByteArray &)>;
    void setHelloValidator(HelloValidator validator) { helloValidator_ = std::move(validator); }

    // 握手超时（毫秒）。attach() 时起一个单次定时器，到点还没出结论就 abort。
    // 必须在 attach() **之前**设置（attach 时才读它）。
    void setTimeoutMs(int ms) { timeoutMs_ = ms; }
    int  timeoutMs() const { return timeoutMs_; }

signals:
    void authenticated(lanrdp::Session *session);
    void rejected(lanrdp::Session *session, lanrdp::AuthServer::RejectReason reason);

private:
    // 生成新 nonce 并发出 CHALLENGE。只在 nonce_ 为空时被调用 ——
    // 每轮握手只发一次，中途换 nonce 会让客户端已算好的响应当场作废。
    void sendChallenge();

    QString      password_;
    Session     *session_     = nullptr;
    QByteArray   nonce_;
    QByteArray   helloPayload_;   // 收到的 HANDSHAKE_REQ 载荷（v9 角色/票据）
    AcceptGuard  acceptGuard_;
    HelloValidator helloValidator_;

    // 一次性闩：给出 OK / DENY 结论后置位，之后的任何响应一律忽略。
    // 对称于 AuthClient 的 done_。缺了它，同一条连接上重发响应会让
    // authenticated 触发多次 —— 上层按「每次 authenticated 就 append + 接一份收帧 lambda」
    // 实现时，同一会话会被注入两次输入、还独占 4 个名额里的 4 个。
    bool         done_ = false;

    // 握手超时定时器（attach 时创建，出结论时停止）。仅本类持有。
    QTimer      *timeoutTimer_ = nullptr;
    int          timeoutMs_    = 10000;
};

// 客户端侧握手（挑战-响应）：发一帧 HANDSHAKE_REQ（v9 起可带角色/票据载荷）声明 + 发起，
// 等服务端 CHALLENGE，回按 v10 KDF 计算的响应（见 computeResponse），再等 OK / DENY。
class AuthClient : public QObject
{
    Q_OBJECT

public:
    // 握手失败的原因：区分「对方明确回了 DENY」与「握手完成前连接就断了」。
    // 版本不一致时对端先发的帧带旧版本号，本端 Session 判流损坏并断开（收不到 DENY）；
    // 若把两者混成一句「口令不正确」，用户会去查口令而不是更新两端版本。
    enum class FailReason
    {
        Denied,        // 收到 HANDSHAKE_DENY：口令错 / 满员 / 载荷不合法
        Disconnected,  // 握手完成前连接断开：可能是版本不一致，也可能是对端退出 / 网络断
    };
    Q_ENUM(FailReason)

    AuthClient(Session *session, QString password, QObject *parent = nullptr);

    // helloPayload：HANDSHAKE_REQ 载荷（协议 v9）。空 = 控制通道（旧调用不变）；
    // 文件通道传 encodeFileChannelHello(ticket) 的 33 B 载荷。
    void start(const QByteArray &helloPayload = QByteArray());

signals:
    void succeeded();
    void failed(lanrdp::AuthClient::FailReason reason);

private:
    Session *session_ = nullptr;
    QString  password_;
    bool     done_ = false;
    // 已回应过的 nonce（防服务端重复发 CHALLENGE 时回两份响应）。
    QByteArray answeredNonce_;
};

} // namespace lanrdp
