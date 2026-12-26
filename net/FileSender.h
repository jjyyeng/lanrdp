#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <memory>

class QFile;
class QCryptographicHash;

namespace lanrdp {

class Session;
struct FileResult;

// 把一个本地文件分块发往对端。
//
// 背压：socket 写缓冲超过高水位就暂停、等 bytesWritten 再继续，所以内存占用
// 与文件大小无关（约 4 MiB + 一块）。单次 pump 还有发送预算，用完会主动让出
// 事件循环，避免传大文件时把界面卡住。
class FileSender : public QObject
{
    Q_OBJECT

public:
    explicit FileSender(Session *session, QObject *parent = nullptr);
    ~FileSender() override;

    // 开始发送。返回 false 表示文件不可读（同时会 emit 一次 finished(false, …)）。
    bool start(const QString &path, std::uint32_t transferId);

    // 主动中止（连接销毁前调用），会 emit 一次 finished(false, …)。
    void abort();

    // 用户主动取消：先发一帧 FILE_CANCEL 让对端立刻清掉半截文件，再 conclude。
    // 不是「传输中」时什么也不做。（v11：等回执期间取消只本地收场，不再发 CANCEL。）
    void cancel();

    // ---- 协议 v11：FILE_RESULT 回执（由文件通道路由层喂进来）----
    // 发完 FILE_END 后进入 AwaitingResult，收到匹配 transferId 的回执才 conclude：
    // 成功 → finished(true, "对方已接收并校验通过")；失败 → finished(false, "对方接收失败：原因")。
    // 失败回执在 Sending 阶段也接受（对端可能在 HEADER 处就拒收），立刻停发并失败；
    // transferId 不匹配 / 非等待阶段（已取消、已超时）的回执一律忽略。
    void onResult(const FileResult &result);

    // 等回执的超时（毫秒，默认 10 s）。测试可调小；<= 0 关闭超时（不推荐）。
    static constexpr int kDefaultResultTimeoutMs = 10 * 1000;
    void setResultTimeoutMs(int ms) { resultTimeoutMs_ = ms; }
    int  resultTimeoutMs() const { return resultTimeoutMs_; }

    // 发送速率上限（字节/秒，0 = 不限）。按块节流：信用不足时用单发定时器
    // 等到下一块的额度够了再继续，不占事件循环自旋。对在途传输立即生效。
    void    setRateLimitBytesPerSecond(quint64 bytesPerSec);
    quint64 rateLimitBytesPerSecond() const { return rateBytesPerSec_; }

    bool       busy() const { return state_ != State::Idle; }
    QString    fileName() const { return name_; }
    quint64    totalBytes() const { return totalSize_; }
    quint64    sentBytes() const { return sent_; }
    QByteArray sha256() const { return sha_; }  // 发送完成后可用

signals:
    void started(const QString &fileName, quint64 totalSize);
    void progress(quint64 sent, quint64 total);
    void finished(bool ok, const QString &path, const QString &message);

private:
    enum class State
    {
        Idle,
        Sending,
        AwaitingResult,   // v11：FILE_END 已发，等对端 FILE_RESULT 回执
    };

    void ensureConnections();
    void pump();              // 在不超水位的前提下尽量多发包
    void scheduleNextPump();  // 排队一次 pump，把控制权还给事件循环
    void conclude(bool ok, const QString &message);
    void sendCancelFrame();   // 发 FILE_CANCEL（连接可写时才发）
    void refillCredit();      // 按速率把时间换算成可发字节额度

    Session                            *session_ = nullptr;
    State                               state_    = State::Idle;
    bool                                connected_ = false;
    bool                                scheduled_ = false;
    QString                             path_;
    QString                             name_;
    std::uint32_t                       transferId_ = 0;
    quint64                             totalSize_  = 0;
    quint64                             sent_       = 0;
    QByteArray                          sha_;
    std::unique_ptr<QFile>              file_;
    std::unique_ptr<QCryptographicHash> hash_;

    // 限速：credit_ 是「现在还能立即发多少字节」（可为负 = 欠账，等时间还）。
    // 上限一块是为了保住突发上限 —— 刚启动或暂停很久后也只放行一块，不倾泻。
    quint64       rateBytesPerSec_ = 0;
    double        credit_          = 0.0;
    QElapsedTimer rateClock_;
    QTimer        rateTimer_;

    QTimer resultTimer_;   // v11：等 FILE_RESULT 回执的超时
    int    resultTimeoutMs_ = kDefaultResultTimeoutMs;
};

} // namespace lanrdp
