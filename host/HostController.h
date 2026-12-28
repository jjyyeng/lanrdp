#pragma once

#include "host/TokenGate.h"
#include "protocol/Frame.h"
#include "protocol/ScreenControl.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QRect>
#include <QSet>
#include <QSize>
#include <QString>
#include <QThread>
#include <QVector>

#include <unordered_map>

class QTimer;

namespace lanrdp {

class AudioCapturer;
class AudioStreamer;
class FileReceiver;
class FileSendQueue;
class HostServer;
class LogPort;
class ScreenStreamer;
class Session;

// 被控端宿主：监听 + 会话池 + 抓屏编码 + 输入注入 + 文件接收 + 输入令牌。
//
// 从前这一整套**内联在 `app/MainWindow`**里（与菜单 / 对话框 / 状态栏挤在同一个类），
// 后果是「被控链路 = GUI 线程」这件事没有任何边界可循。本类把边界划出来：
// **对外只给信号与查询，不暴露任何内部对象指针** —— 这样日后要把整个对象
// `moveToThread` 搬到工作线程时，调用方一行都不用改。
//
// 本类**不依赖任何 QWidget / QClipboard**（因此可以进 `lanrdp_core`）：
// · 本机预览帧以 `previewFrame()` 送出去，画不画由 UI 决定；
// · 剪贴板只做「这一帧的发送者是否持令牌」的判定，正文原样交给 UI 侧写系统剪贴板。
class HostController : public QObject
{
    Q_OBJECT

public:
    // 一个已入池控制端的只读快照（UI 画「已连 N 个」列表用）。
    // 给快照而不是给 Session* 列表，是为了让 UI 不必自己算「谁持令牌」。
    struct ClientInfo
    {
        // 会话的单调标识，**不是指针**：那条会话可能已经释放、地址又被新连接复用。
        // 按 id 回查最坏是 no-op，按指针回查会踢错人。
        quint64 sessionId = 0;
        QString peer;               // "ip:port"
        bool    isHolder = false;   // 当前是否持输入令牌
    };

    // 给 UI 的**只读快照**，按值跨线程送过去。
    //
    // 为什么要这么一坨：本对象将来跑在工作线程上，**GUI 侧一次都不能去读它的成员**
    //（那是跨线程读，UB）。所以把 UI 会查的一切（状态 + 列表 + 统计）打包成一个值，
    // 由工作线程在状态变化时推过去；GUI 只读自己那份缓存。
    struct UiState
    {
        bool                listening   = false;
        bool                inputLocked = false;
        int                 clientCount = 0;
        QVector<ClientInfo> clients;

        quint64 framesSent        = 0;
        quint64 bytesSent         = 0;
        quint64 injectedCount     = 0;
        quint64 injectFailedCount = 0;
    };

    // logPort 可为空（则不记日志）。生命周期由调用方保证：**必须活得比本对象久**。
    explicit HostController(LogPort *logPort = nullptr, QObject *parent = nullptr);
    ~HostController() override;

    // 开始监听。port = 0 表示由系统分配临时端口（测试用）。
    // 已监听时先干净地停掉上一轮（与从前「重复调用 startHost」的语义一致）。
    // 返回 false = 起不来，原因已由 listenFailed() 给出。
    bool start(quint16 port, const QString &password);

    // 停止监听并断开全部控制端（窗口保留，可再次 start()）。幂等。
    void stop();

    bool    isListening() const;
    quint16 port() const;

    // 编码方式（用户**意图**；H.264 打不开时 ScreenStreamer 会自行降级为裸帧）。
    // 写访问器 —— 与 setPreviewEnabled 同规矩：Debug 下断言在本线程（见 .cpp）。
    void setCodec(bool useH264, int bitrateBps = 12 * 1000 * 1000);
    bool usesH264() const { return useH264_; }
    int  bitrate() const { return bitrate_; }

    // 接收文件的落盘目录。调用方负责在 start() 之前给一个非空默认值
    // ——本类刻意不内建默认值，免得又引入一个「相对路径按进程 CWD 解析」的坑。
    // 写访问器 —— 同 setCodec：Debug 下断言在本线程。
    void    setReceiveDir(const QString &dir);
    QString receiveDir() const { return receiveDir_; }

    // 本机预览开关。**关闭时根本不 emit `previewFrame`** —— 过滤必须留在这一侧：
    // 跨线程投递下，GUI 若被模态循环占住，队列会积压（4K 每帧独立缓冲 ≈33 MB，
    // 20 s 就够上 GB）。`frameSizeChanged` 仍无条件发（状态栏要用）。
    //
    // ⚠️ 这是**写**访问器：必须在本对象所属线程调用（GUI 侧走 `MainWindow::postToHost`）。
    // 把这条纪律从注释变成 Debug 下当场可见的失败 —— 否则漏一个调用点就是无痕数据竞争。
    // 实现放在 .cpp：要联动 ScreenStreamer::setPreviewImageRequired（这里是前置声明，
    // 头文件里调不了它的成员）。
    void setPreviewEnabled(bool on);
    bool previewEnabled() const { return previewEnabled_; }

    // 是否允许用显卡做 BGRA -> NV12 的色彩转换（设置里的那个开关，默认开）。
    // 关掉只是慢（4K 每帧多约 10 ms），画面不变；唯一的用途是现场排除显卡路径。
    // ⚠️ 与 setPreviewEnabled 同规矩：写访问器，必须在本对象所属线程调用。
    void setGpuConversionEnabled(bool on);
    bool gpuConversionEnabled() const { return gpuConversionEnabled_; }

    // 剪贴板（UI 侧调，投递到本线程执行）：把已编码好的帧发给当前持令牌的控制端。
    // UI 不能自己做这件事 —— 它手里既没有可靠的持有者指针，也不能碰工作线程的 socket。
    void sendClipboardFrame(const Frame &frame);

    // 反向发文件：把机主剪贴板里的这批文件发给**正在操作本机**的那一端。
    // 门 = 有人持令牌；没人在操作时返回 false 并记一行日志 —— 把机主的剪贴板
    // 推给一个「只看着屏幕」的人，等于绕过「谁在操作」这条线。
    // 返回 false 只表示「一个都发不出去」，随后仍可能有文件在传（串行队列）。
    bool sendClipboardFilesToHolder(const QStringList &paths);

    // 机主自己挑的文件（【被控 → 发送文件…】）：同一个收件人、同一道门，
    // 区别只在**不发剪贴板清单** —— 那批是「要凑齐写对方剪贴板」的，这几个不是。
    bool sendFilesToHolder(const QStringList &paths);

    // 取消正在发给持有者的文件：中止在途那份（对端立刻清理半截文件）并清空队列。
    void cancelSendToHolder();

    // 文件发送速率上限（字节/秒，0 = 不限；两个方向共用同一个设置值）。
    // 写访问器：宿主线程调用（GUI 走 postToHost）。
    void    setSendRateLimitBytesPerSecond(quint64 bytesPerSec);
    quint64 sendRateLimitBytesPerSecond() const { return sendRateBytesPerSec_; }

    // 现在有没有人持令牌（= 有没有能接收剪贴板文件的那一端）。纯读，给 UI 判按钮用。
    bool hasInputHolder() const { return holderSession() != nullptr; }

    QVector<ClientInfo> clients() const;
    int  clientCount() const;
    void dropClient(quint64 sessionId);
    void dropAllClients();

    // ---- 输入令牌 ----
    bool     inputLocked() const;
    Session *holderSession() const;
    void     takeInput();    // 三段式 lock -> release -> 通知对端（顺序不能反）
    void     unlockInput();

    // ---- 隐私遮挡 ----
    //
    // 一键：本机那一层黑窗由 UI 盖（`app/PrivacyCurtain`），**这里**负责另外两件 ——
    // 缺一件就是半成品：
    // · 停发帧 + 发一帧纯黑 IDR + 广播 `SCREEN_CURTAIN`（v11）⇒ 控制端黑屏并提示
    //   「对方已开启隐私遮挡」（不再定格最后一帧）
    // · 收回并锁定操作权 ⇒ 黑着屏还被注入，是机主最看不见自己在被做什么的状态
    //
    // 幂等。进入时若本来就锁着，退出时**不会替机主解锁**（记在 curtainLockedInput_）。
    // 遮挡状态**跨 stop()/start() 保持**：停监听不会清掉推流的暂停位，重新监听时补一次锁。
    void setPrivacyCurtain(bool on);
    bool privacyCurtain() const { return curtainOn_; }

    // ---- 统计与诊断（状态栏 / 日志口径）----
    quint64 framesSent() const;
    quint64 bytesSent() const;
    quint64 injectedCount() const { return injectedCount_; }
    quint64 injectFailedCount() const { return injectFailedCount_; }
    quint64 inputThrottledCount() const { return inputThrottledCount_; }

    // 输入注入令牌桶：每秒 perSecond 次、可突发 burst 次（默认 500 / 32）。
    // 只限非「释放类」事件 —— 拦住抬起会把对端的键卡住。写访问器，宿主线程调用。
    void setInputRateLimit(int perSecond, int burst);
    // 「操作权请求被拒」日志按会话限频的间隔（默认 5000 ms；0 = 不限频）。
    // 同一会话在窗口内被拒多次只记一行，下一行带上期间漏记的次数。
    void setTokenRejectLogIntervalMs(int ms);
    QString sourceInfo() const;
    QString codecInfo() const;

    // 音频采集线程是否在跑（诊断 / 测试用；原子读，可跨线程问）。
    // 它的生命周期与「有没有控制端」绑定：第一个目标接入时起、最后一个离开时停。
    bool audioCaptureRunning() const;
    QString audioInfo() const;

    // ---- 多屏（协议 v5）----
    // 当前正在编的那块屏（枚举 index）。首次抓帧前报主屏；没有可用屏时 -1。
    // 「屏列表 + 当前哪块」的唯一事实在 `ScreenStreamer::outputIndex()` 与实时枚举里，
    // 本类不另存一份状态位（否则切屏失败 / 拔屏回落时两份会说不一样的话）。
    int screenOutputIndex() const;
    // 当前屏列表的条数（诊断 / 测试用）。
    int screenCount() const;

signals:
    void listening(quint16 port);
    void listenFailed(quint16 port, const QString &reason);

    // 日志 / 状态栏文案由 UI 决定怎么呈现（落盘、状态栏、stderr…）。
    // 本类自己只往 logPort 写文件，不碰任何界面。
    void logLine(const QString &line);

    void statusText(const QString &text);

    // UI 快照：状态 / 列表 / 统计任何一处变化时推给 GUI（跨线程自动排队）。
    // 取代了原来的 `clientListChanged()` —— 列表也是快照的一部分，不必单独发。
    // ⚠️ 「令牌易主」也走这条：列表与剪贴板目标本来就该同一时刻刷新。
    void uiStateChanged(const lanrdp::HostController::UiState &state);

    void previewFrame(const QImage &frame);    // 本机预览帧（UI 决定画不画）
    void frameSizeChanged(const QSize &size);  // 状态栏分辨率口径

    // 接收文件：只报事件与数字，文案 / 进度条由 UI 侧做。
    void fileStarted(const QString &name, quint64 total);
    void fileProgress(quint64 received, quint64 total);
    void fileReceived(bool ok, const QString &path, const QString &message);

    // **发送**文件（被控端 → 控制端，剪贴板文件反向）。与上面三条分开的信号：
    // 一个窗口能同时是「被控端在收」和「被控端在发」，共用一套就会把两条进度混在一起。
    void fileSendStarted(const QString &name, quint64 total);
    void fileSendProgress(quint64 sent, quint64 total);
    void fileSendFinished(bool ok, const QString &path, const QString &message);

    void inputInjected(int kind);  // 成功注入一次（状态栏计数用）
    void captureFailed(const QString &error);

    // 收到**持令牌者**发来的剪贴板帧（原样转发；写系统剪贴板由 UI 侧做，
    // 因为 `QClipboard` 只能在 GUI 线程碰）。
    void clipboardFrameReceived(const Frame &frame);

private:
    // TokenGate 的身份是「绝不复用」的单调 id，而调用方手上只有 Session*。
    // 这里惰性分配 + 反向查表；⚠️ 会话销毁时必须 erase，否则新会话落在同一地址
    // 会「继承」旧持有者的令牌。
    TokenGate::Token tokenOf(Session *s);
    Session         *sessionOfToken(TokenGate::Token t) const;
    // 纯读版：不改身份表，供 clients() 这类查询用。
    bool isHolderOf(Session *s) const;

    // 会话事件（都是 HostServer / Session 的信号出口）。
    void handleAuthenticated(Session *session);
    void handleRejected(Session *session);
    void handleDisconnected(Session *session);
    void handleSessionFrame(Session *session, const Frame &frame);

    // 文件通道（协议 v9）：每个已鉴权控制会话最多一条。文件内容与剪贴板文件清单
    // 只从文件通道收，权限按所属控制会话的令牌判定。
    void handleFileChannelReady(Session *fileSession, Session *controlSession);
    void handleFileChannelClosed(Session *fileSession, Session *controlSession);
    void handleFileChannelRejected(Session *fileSession);
    void handleFileChannelFrame(Session *controlSession, const Frame &frame);

    // 幂等：在当前线程里建立内部定时器（只从 start() 调）。
    void ensureTimers();
    // 令牌因「空闲超时」被让出后的统一善后：通知本人 + 补发松开 + 记一行日志。
    // 两条触发路径共用（低频定时器 / 有人来抢时的惰性判定）—— 措辞分叉过，
    // 其中一条曾经完全没通知被过期者，对方界面一直显示握着操作权。
    void announceIdleRelease(TokenGate::Token expired);
    // 若我们注入过「按下」却还没注入过「抬起」，就替对端补一针抬起（鼠标 + 键盘）。
    // 调用时机：连接断开 / 收回令牌 / 停止监听 —— 那些「对端的抬起再也送不到」的时刻。
    // ⚠️ 键盘与鼠标必须一起补：鼠标键卡住顶多拖拽不松手，修饰键卡住会让被控端
    // 后续**所有**输入变形，而且键盘没有任何自动恢复的途径。
    void releaseStuckInput(const QString &reason);
    // 注入令牌桶取一枚令牌（空桶返回 false）。见 setInputRateLimit()。
    bool takeInputToken();
    // 按会话限频地记录一次「操作权请求被拒」。见 setTokenRejectLogIntervalMs()。
    void logTokenReject(Session *session, const QString &reason);
    // 当前状态的快照 + 推给 UI。任何会改变状态的路径收尾都要调一次 notifyUi()。
    UiState uiState() const;
    void    notifyUi();
    void applyCodec();
    void ensureFileReceiver();
    // 被控端 → 控制端的发送队列：按需建、换人就换绑。
    // `what` 只用于日志措辞（「剪贴板里的」/「要发的」）与「要不要先发清单」。
    bool startSendToHolder(const QStringList &paths, bool clipboardBatch, const QString &what);
    void abortSenderToHolder();
    // 幂等：在当前线程里建音频扇出 + 采集线程（只从 start() 调）。
    // 采集起来了不等于在跑 —— 由「有目标接入」驱动（见 handleAuthenticated）。
    void ensureAudio();
    QRect targetMonitorRect() const;
    void  onIdleCheck();

    // ---- 多屏 ----
    // 把「屏列表 + 当前哪块」广播给**所有**被控会话。
    // 只在三处调用：某连接鉴权通过、收到 SCREEN_SELECT 之后、状态需要校正时。
    // 一份权威状态发给所有人，控制端之间就不可能对「现在推的是哪块」有分歧。
    void broadcastScreenList();
    // 协议 v11：把隐私遮挡状态（SCREEN_CURTAIN）广播给所有已鉴权控制会话。
    // 只在开启 / 解除遮挡时调用；遮挡期间新连入的会话在 handleAuthenticated 里单独补发。
    void broadcastScreenCurtain(bool on);
    // 处理一次选屏**请求**：校验 → 生效（或拒绝）→ 无论成败都回一份新状态。
    void applyScreenSelect(quint8 index);
    // 把实时枚举结果转成线上用的几何（按值，可跨线程带）。
    static QVector<lanrdp::ScreenInfo> currentScreens();

    LogPort *logPort_ = nullptr;   // 不持有

    HostServer     *host_         = nullptr;
    ScreenStreamer *streamer_     = nullptr;
    FileReceiver   *fileReceiver_ = nullptr;
    // 反向发文件（被控端 → 正在操作本机的那一端）。只在有人持令牌时才用得上；
    // 剪贴板那批与机主手挑的都走这一个队列（一次只能传一份，混两个队列会撞）。
    FileSendQueue  *senderToHolder_ = nullptr;
    quint64         sendRateBytesPerSec_ = 0;

    // 隐私遮挡状态（见 setPrivacyCurtain）。`curtainLockedInput_` 只表达
    // 「这一次的锁是我加的」—— 机主自己锁的那种，退出遮挡时不能被我解开。
    bool curtainOn_          = false;
    bool curtainLockedInput_ = false;

    // 音频：扇出（宿主线程）+ 采集线程（自己的线程）。
    // 采集线程是 QThread 子类，随本对象析构 —— 析构里会 `stopAndWait()`。
    AudioStreamer *audio_         = nullptr;
    AudioCapturer *audioCapturer_ = nullptr;

    TokenGate tokenGate_;
    std::unordered_map<Session *, TokenGate::Token> tokenIds_;
    // 控制会话 -> 它的文件通道会话（协议 v9；仅本线程用）。
    std::unordered_map<Session *, Session *> fileSessions_;

    // 输入注入令牌桶（见 setInputRateLimit）。
    int           inputRatePerSec_   = 500;
    int           inputBurst_        = 32;
    double        inputTokens_       = 32.0;
    QElapsedTimer inputTokenClock_;
    qint64        inputTokenRefillAtNs_ = 0;
    quint64       inputThrottledCount_  = 0;
    quint64       inputThrottleDroppedSinceLog_ = 0;
    QElapsedTimer inputThrottleLogClock_;

    // 「操作权请求被拒」日志的按会话限频状态。
    struct RejectLogState
    {
        qint64  lastMs     = -1;   // -1 = 还没记过
        quint64 suppressed = 0;    // 本窗口内被限频吞掉的次数
    };
    int                                   rejectLogIntervalMs_ = 5000;
    QElapsedTimer                         rejectLogClock_;
    std::unordered_map<Session *, RejectLogState> rejectLogState_;

    QTimer *idleTimer_    = nullptr;  // 5 s：空闲持有者的兜底判定
    QTimer *statsTimer_   = nullptr;  // 1 s：把统计推给 UI（跨线程不能按需读取）

    bool previewEnabled_ = false;     // 见 setPreviewEnabled()
    bool gpuConversionEnabled_ = true;   // 见 setGpuConversionEnabled()

    QString receiveDir_;
    bool    useH264_ = true;
    int     bitrate_ = 12 * 1000 * 1000;

    // 逻辑按下的鼠标键掩码（位 0 左 / 位 1 右 / 位 2 中）。
    // 「逻辑」= 我们**注入过按下、还没注入过抬起**，与物理键无关。
    // 只服务于 releaseStuckInput()：净身出户时若掩码非 0，就说明对端还欠我们一针抬起。
    quint32 mouseButtonsDown_  = 0;
    // 同上，记键盘。用集合而非位掩码：VK 取值范围太宽。
    // ⚠️ 存的是复合键（vk + 扩展位）：左右 Ctrl / Alt / Win 共用同一个 VK，
    // 只按 vk 记会让两个键互相销账，补抬起时还会把右键抬成左键。
    QSet<std::uint32_t> keysDown_;
    quint64 injectedCount_     = 0;
    quint64 injectFailedCount_ = 0;
};

} // namespace lanrdp

// 跨线程排队投递要求 Qt 认识这个类型（Qt 6 会据此自动注册）。
Q_DECLARE_METATYPE(lanrdp::HostController::UiState)
