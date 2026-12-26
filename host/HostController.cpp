#include "host/HostController.h"

#include "common/LogPort.h"
#include "host/AudioCapturer.h"
#include "host/AudioStreamer.h"
#include "host/InputInjector.h"
#include "host/ScreenCapturer.h"
#include "host/ScreenStreamer.h"
#include "net/FileReceiver.h"
#include "net/FileSendQueue.h"
#include "net/HostServer.h"
#include "net/Session.h"
#include "protocol/FileChannel.h"
#include "protocol/FileTransfer.h"
#include "protocol/InputEvent.h"
#include "protocol/ScreenControl.h"
#include "protocol/ScreenCurtain.h"

#include <QStringList>
#include <QTcpSocket>
#include <QTimer>

#include <utility>

namespace lanrdp {

namespace {

// 空闲让出的兜底判定粒度（与从前 MainWindow 的 5 s 一致）。
constexpr int kIdleCheckIntervalMs = 5000;
// 统计推给 UI 的周期。GUI 不能按需来读（跨线程），只能由本线程主动送。
constexpr int kStatsIntervalMs = 1000;
// 输入被限流的日志最短间隔（持续过密时每 5 s 汇总一行）。
constexpr int kInputThrottleLogIntervalMs = 5000;

// 「ip:port」形式的对端标识（日志与列表都用它）。
QString peerName(const Session *s)
{
    if (!s || !s->socket())
        return QStringLiteral("?");
    return QStringLiteral("%1:%2")
        .arg(s->socket()->peerAddress().toString())
        .arg(s->socket()->peerPort());
}

// 毫秒写成人话。整分钟才用「分钟」，否则用「秒」——
// 这样验收时把超时常量临时改小（如 12 s）日志也不会自相矛盾。
// ⚠️ 只进日志，不进界面，所以保持中文、不走 tr()。
QString humanDuration(qint64 ms)
{
    const qint64 secs = ms / 1000;
    if (secs >= 60 && secs % 60 == 0)
        return QStringLiteral("%1 分钟").arg(secs / 60);
    return QStringLiteral("%1 秒").arg(secs);
}

} // namespace

HostController::HostController(LogPort *logPort, QObject *parent)
    : QObject(parent)
    , logPort_(logPort)
{
    // ⚠️ 这里**故意不建任何 QTimer** —— 全部推迟到 start()。
    //
    // `QTimer` 的线程亲和性在**构造时**确定，而本对象会被 `moveToThread` 搬到
    // 工作线程。把「创建」集中到 start()（在工作线程里执行）
    // ⇒ 亲和性只有**一个决定点**，而不是一半靠 `moveToThread` 的隐式子对象语义；
    // 顺带让「构造后没有 QTimer」成为一条可断言的不变量
    //（tests/test_hostcontroller.cpp::timersExistOnlyAfterStart）。
    //
    // ⚠️ 代价：对象一旦有 parent 就完全不能 `moveToThread` —— 创建方必须传 nullptr。
}

// 幂等：在**当前线程**里建立内部定时器。
//
// 只从 start() 调用 —— 那一刻本对象已经在它真正归属的线程上了。
void HostController::ensureTimers()
{
    // 空闲让出的兜底判定（5 s）：只在监听期间跑（起停在 start/stop 里控制）。
    // 没人来请求令牌时状态不会自己更新，只有它能收回「人走了但连接还活着」的令牌。
    if (!idleTimer_) {
        idleTimer_ = new QTimer(this);
        idleTimer_->setInterval(kIdleCheckIntervalMs);
        connect(idleTimer_, &QTimer::timeout, this, &HostController::onIdleCheck);
    }

    // 统计：每秒推一次快照。菜单 / 列表那些是**事件驱动**的（notifyUi 在变化处），
    // 但「帧率 / 带宽」这类计数是连续变化的，等不到事件 —— 只能定时送。
    //
    // ⚠️ 这个定时器创建后**有意永不停止**（stop() 里不停），与 idleTimer_ 不同：
    // 它只做每秒一次 notifyUi()，停止监听后代价是空刷（微秒级）；若在 stop() 里停掉，
    // 这里就必须改成「已存在则 start()」，否则第二次开始监听后状态栏再也不刷新 ——
    // 一个很隐蔽的回归。真要停请两边一起改，并补一条 start→stop→start 的用例。
    if (!statsTimer_) {
        statsTimer_ = new QTimer(this);
        statsTimer_->setInterval(kStatsIntervalMs);
        connect(statsTimer_, &QTimer::timeout, this, [this] { notifyUi(); });
        statsTimer_->start();
    }
}

HostController::~HostController()
{
    stop();
}

// 幂等：建音频扇出 + 采集线程，并把两者接起来。
//
// 采集线程**不在这里启动** —— 由「第一个控制端接入」驱动（见 handleAuthenticated）。
// 没人听的时候不做 loopback 采集：那是一条常年跑着的设备流，白耗电也白占设备。
void HostController::ensureAudio()
{
    if (audio_)
        return;

    audio_ = new AudioStreamer(this);

    // 采集线程是本对象的子对象 ⇒ 由析构收尾。它的 **QObject 亲和性**在宿主线程，
    // `run()` 在自己的线程里跑；析构时 `~AudioCapturer` 会 `stopAndWait()`（有界）。
    audioCapturer_ = new AudioCapturer(this);

    connect(audioCapturer_, &AudioCapturer::chunkReady, this,
            [this](qint64 tsMs, const QByteArray &pcm, const AudioFormat &format) {
                if (audio_)
                    audio_->submit(format, tsMs, pcm);
            });

    // 格式只在首次 / 变化时发一次：这是「用户要知道的」级别，不是每块的噪声。
    connect(audioCapturer_, &AudioCapturer::formatChanged, this,
            [this](const AudioFormat &format) {
                emit logLine(QStringLiteral("音频采集：%1 Hz / %2 声道 / 每块 %3 ms")
                                 .arg(format.sampleRate)
                                 .arg(format.channels)
                                 .arg(format.blockMs));
            });

    // 音频起不来**不影响画面**：只记一行日志 + 状态栏，不弹框、不停流。
    connect(audioCapturer_, &AudioCapturer::failed, this, [this](const QString &reason) {
        emit logLine(QStringLiteral("音频采集不可用（画面不受影响）：%1").arg(reason));
        emit statusText(tr("对方听不到声音：音频采集不可用"));
    });
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

bool HostController::start(quint16 port, const QString &password)
{
    // 重复调用（或先「停止监听」再启动）时，先干净地拆掉上一轮，避免残留野 target。
    if (host_)
        stop();

    // 内部定时器与看门狗线程在这里才建立 —— 见构造函数里的说明。
    ensureTimers();

    if (!streamer_) {
        streamer_ = new ScreenStreamer(this);

        // 本机预览：关着就**根本不发**。
        // 跨线程投递下这不只是省事 —— GUI 若被模态循环占住，队列会积压（4K 每帧
        // 独立缓冲 ≈33 MB）⇒ 必须由**本侧**过滤，而不是「发了让 GUI 丢掉」。
        connect(streamer_, &ScreenStreamer::frameCaptured, this, [this](const QImage &frame) {
            if (previewEnabled_)
                emit previewFrame(frame);
            // 帧尺寸无条件上报：它是状态栏的分辨率口径，与本机预览开关无关。
            emit frameSizeChanged(frame.size());
        });

        // NV12 快速路径不产出 QImage，尺寸只能单独报（同样是状态栏的分辨率口径）。
        connect(streamer_, &ScreenStreamer::frameSizeChanged, this,
                &HostController::frameSizeChanged);

        // 「抓屏走的是显卡还是 CPU」——只报一次，进日志。
        connect(streamer_, &ScreenStreamer::captureNote, this, [this](const QString &note) {
            emit logLine(note);
        });

        // 预览要一张 QImage ⇒ 抓屏必须先出 QImage（放弃 NV12 快速路径）。
        streamer_->setPreviewImageRequired(previewEnabled_);
        // 这里的默认值也是「开」；显式下发是为了让「配置在 start() 之前就被改过」
        // 这种顺序无关紧要 —— 谁先谁后都以 HostController 里的这份为准。
        streamer_->setGpuConversionEnabled(gpuConversionEnabled_);

        connect(streamer_, &ScreenStreamer::failed, this, [this](const QString &error) {
            emit logLine(QStringLiteral("抓屏失败，已停止推送：%1").arg(error));
            emit statusText(tr("画面采集失败"));
            emit captureFailed(error);
        });

        // 抓屏**暂时**失效（UAC 安全桌面 / 锁屏 / 分辨率变化…）会自愈、不停流。
        // 这里只做可见性提示，让人知道「不是死了，是在重试」。
        connect(streamer_, &ScreenStreamer::captureInterrupted, this, [this](const QString &reason) {
            emit logLine(QStringLiteral("画面采集中断，正在自动重试：%1").arg(reason));
            emit statusText(tr("画面中断，重试中…"));
        });

        connect(streamer_, &ScreenStreamer::captureResumed, this, [this]() {
            emit logLine(QStringLiteral("画面采集已恢复"));
        });

        connect(streamer_, &ScreenStreamer::codecFallback, this, [this](const QString &reason) {
            emit logLine(QStringLiteral("H.264 编码不可用，已退回裸帧：%1").arg(reason));
        });

        // 编码器能力受限（目前 = 没有 ICodecAPI）。非致命，但必须让人看见 ——
        // 否则「码率设了没效果」「新观看者要等好几秒才出画」都会成为无从解释的现象。
        connect(streamer_, &ScreenStreamer::encoderNote, this, [this](const QString &note) {
            emit logLine(QStringLiteral("编码器说明：%1").arg(note));
        });

        // 性能打点（`LANRDP_PERF=1` 才生效；开关本身在 ScreenStreamer 构造里读）。
        // 只写日志、不参与任何控制流，关掉时零开销。
        // · 注入计数走 lambda 取本对象的累计值：它只在 hostThread_ 上被读写，
        //   与 onTick 同线程，不需要原子。
        // · 日志走 emit logLine 而不是 qWarning —— 全仓没有 qInstallMessageHandler，
        //   qWarning 只到 stderr，进不了 lanrdp.log，而那是唯一能看到它的地方。
        if (streamer_->profilingEnabled()) {
            streamer_->setInjectedCounter([this]() { return injectedCount_; });
            connect(streamer_, &ScreenStreamer::perfSample, this,
                    [this](const QString &line) { emit logLine(line); });
            emit logLine(QStringLiteral("性能打点已开启（LANRDP_PERF=1）：每 25 帧汇总一行 perf"));
        }

        // 某个控制端接收太慢、积压持续超上限 ⇒ 已被停止推帧。这里把连接断开，
        // 既释放名额，也让对端明确知道「被踢了」而不是「画面卡住」。
        connect(streamer_, &ScreenStreamer::targetCongested, this,
                [this](Session *session, const QString &reason) {
                    emit logLine(QStringLiteral("接收端过慢，已断开该连接：%1").arg(reason));
                    emit statusText(tr("已断开一个网络过慢的控制端"));
                    if (session && session->socket())
                        session->socket()->disconnectFromHost();
                });
    }

    // 应用当前的编码选择（无论 streamer_ 是新建还是复用）。
    applyCodec();

    // 遮挡还开着（用户在遮挡期间停过监听又再开）：锁必须重新落下 ——
    // stop() 会清锁，而「本机黑着屏、对端却能操作」是最糟的一种状态。
    // 推流的暂停位不用重设：它挂在 streamer_ 上，stop() 只停定时器、不清暂停位。
    // 这里直接锁门而不用 takeInput()：还没人会连上来，那句「原持有者」日志是噪音。
    if (curtainOn_) {
        curtainLockedInput_ = true;
        tokenGate_.lock();
    }

    // 多屏：每次开始监听都回到主屏。选屏是**本次会话的临时状态**，不落盘
    //（与界面里那两项全局偏好同规矩），上一轮有人切到屏 2 不该影响下一轮。
    if (streamer_)
        streamer_->setOutputIndex(-1);

    // 音频对象（扇出 + 采集线程）在此建立；真正开采集要等有控制端接入。
    ensureAudio();

    host_ = new HostServer(password, this);

    connect(host_, &HostServer::listening, this, &HostController::listening);

    // 监听失败：把可行动的原因记进日志并原样转发（`--host` 无界面模式靠它
    // 打 stderr 并以非 0 退出，而不是默默挂着让人以为服务已经起来了）。
    connect(host_, &HostServer::listenFailed, this, [this](quint16 failedPort, const QString &reason) {
        emit logLine(reason);
        emit listenFailed(failedPort, reason);
    });

    connect(host_, &HostServer::clientAuthenticated, this, &HostController::handleAuthenticated);
    connect(host_, &HostServer::clientRejected, this, &HostController::handleRejected);
    connect(host_, &HostServer::clientDisconnected, this, &HostController::handleDisconnected);
    connect(host_, &HostServer::fileChannelReady, this, &HostController::handleFileChannelReady);
    connect(host_, &HostServer::fileChannelClosed, this, &HostController::handleFileChannelClosed);
    connect(host_, &HostServer::fileChannelRejected, this,
            &HostController::handleFileChannelRejected);

    // 来源不在局域网：连接被直接掐掉，但必须留痕 —— 否则「另一台机器怎么都连不上」
    // 会被当成程序坏了，而真实原因是它走了 VPN / 另一个网段（0.0.0.0 让这些路也通）。
    connect(host_, &HostServer::peerOutsideLan, this, [this](const QString &sourceIp) {
        emit logLine(QStringLiteral("已拒绝来自 %1 的连接：不在本机任何局域网网卡所在的子网内")
                         .arg(sourceIp));
    });

    if (!host_->listen(port)) {
        // 具体原因已由 listenFailed 那一路给出，这里只回「起不来」。
        return false;
    }

    if (idleTimer_)
        idleTimer_->start();   // 空闲让出的兜底判定只在监听期间跑

    emit logLine(QStringLiteral("正在监听 0.0.0.0:%1").arg(host_->port()));
    emit statusText(tr("监听中：端口 %1").arg(host_->port()));
    notifyUi();   // 状态变了 —— 让 UI 那份快照立刻跟上
    return true;
}

// 兜底：我们注入过「按下」、却还没注入过「抬起」时，替对端补一针松开（鼠标 + 键盘）。
//
// 场景：网络正好在按下与抬起之间断掉 / 控制端被踢 / 机主收回输入权 / 停止监听 ——
// 那一针「抬起」再也送不到，被控端的鼠标键就会一直停在按下态（表现为拖拽不松手），
// 键盘同理（Shift 卡住则后续输入全大写，Ctrl 卡住则点什么都是组合键）。
// ⚠️ 这不是靠计时猜：`mouseButtonsDown_` / `keysDown_` 只在我们**确实注入成功**过
// 按下时才非空，且收到抬起就清掉 —— 所以正常操作永远不会被误伤。
void HostController::releaseStuckInput(const QString &reason)
{
    if (mouseButtonsDown_ == 0 && keysDown_.isEmpty())
        return;

    const bool                   hadMouse = mouseButtonsDown_ != 0;
    const QSet<std::uint32_t>    keys     = keysDown_;
    mouseButtonsDown_                    = 0;
    keysDown_.clear();

    // 鼠标与键盘是两种 INPUT，只能分两次提交；任何一边被拒都算失败。
    const bool mouseOk = hadMouse ? lanrdp::releaseAllMouseButtons() : true;
    const bool keysOk  = lanrdp::releaseKeys(keys);

    // 这一段只用来拼日志正文（logLine），保持中文、不进翻译表。
    QStringList what;
    if (hadMouse)
        what << QStringLiteral("鼠标");
    if (!keys.isEmpty())
        what << QStringLiteral("%1 个按键").arg(keys.size());
    const QString detail = what.join(QStringLiteral(" 与 "));

    emit logLine((mouseOk && keysOk)
                     ? QStringLiteral("⚠ %1：补发了 %2 的「抬起」（否则被控端会一直按着不放）")
                           .arg(reason, detail)
                     : QStringLiteral("⚠ %1：想补发 %2 的「抬起」，但被系统拒绝（目标窗口权限更高？）")
                           .arg(reason, detail));
}

void HostController::setInputRateLimit(int perSecond, int burst)
{
    Q_ASSERT(QThread::currentThread() == thread());
    inputRatePerSec_     = qMax(1, perSecond);
    inputBurst_          = qMax(1, burst);
    inputTokens_         = double(inputBurst_);
    inputTokenRefillAtNs_ = 0;
    inputTokenClock_.invalidate();
}

void HostController::setTokenRejectLogIntervalMs(int ms)
{
    Q_ASSERT(QThread::currentThread() == thread());
    rejectLogIntervalMs_ = qMax(0, ms);
}

bool HostController::takeInputToken()
{
    if (!inputTokenClock_.isValid()) {
        inputTokenClock_.start();
        inputTokenRefillAtNs_ = 0;
        inputTokens_          = double(inputBurst_);
    } else {
        const qint64 nowNs = inputTokenClock_.nsecsElapsed();
        const qint64 deltaNs = qMax<qint64>(0, nowNs - inputTokenRefillAtNs_);
        inputTokenRefillAtNs_ = nowNs;
        inputTokens_ = qMin(double(inputBurst_),
                            inputTokens_ + double(deltaNs) * double(inputRatePerSec_) / 1e9);
    }
    if (inputTokens_ >= 1.0) {
        inputTokens_ -= 1.0;
        return true;
    }
    return false;
}

void HostController::logTokenReject(Session *session, const QString &reason)
{
    if (!rejectLogClock_.isValid())
        rejectLogClock_.start();
    const qint64 nowMs = rejectLogClock_.elapsed();

    RejectLogState &st = rejectLogState_[session];
    if (rejectLogIntervalMs_ > 0 && st.lastMs >= 0
        && (nowMs - st.lastMs) < rejectLogIntervalMs_) {
        ++st.suppressed;
        return;
    }

    QString line = QStringLiteral("操作权请求被拒（%1）：%2").arg(reason, peerName(session));
    if (st.suppressed > 0)
        line += QStringLiteral("（另有 %1 次未记）").arg(st.suppressed);
    emit logLine(line);
    st.lastMs     = nowMs;
    st.suppressed = 0;
}

void HostController::stop()
{
    // 先补掉悬空的按下：停监听之后，对端就算想送「抬起」也没路了。
    releaseStuckInput(QStringLiteral("停止监听"));

    // 音频采集线程必须**在摘会话之前**停：它的块要经 Session 发出去，
    // 会话正在被销毁时往里面写就是踩悬空指针。`stopAndWait` 有界（循环最长阻塞 50 ms）。
    if (audioCapturer_)
        audioCapturer_->stopAndWait();
    if (audio_)
        audio_->clearTargets();

    if (!host_)
        return;

    // 必须先把与会话绑定的东西逐个摘掉：host_ 是这些 Session 的父对象，
    // 一旦销毁，clientDisconnected 就没机会再发出来，streamer 会残留野 target。
    const QVector<Session *> sessions = host_->sessions();
    for (Session *s : sessions) {
        tokenGate_.remove(tokenOf(s));
        if (streamer_)
            streamer_->removeTarget(s);
    }
    // 全部会话都要走了：身份表整体清空（被控端是唯一使用 tokenGate_ 的角色）。
    tokenIds_.clear();
    rejectLogState_.clear();

    // 停止监听一并解锁，否则会留下「一个控制端都看不见、输入却被锁着」的死状态。
    tokenGate_.unlock();
    if (idleTimer_)
        idleTimer_->stop();

    if (sessions.isEmpty() && streamer_)
        streamer_->clearTargets();
    if (streamer_)
        streamer_->stop();

    if (fileReceiver_) {   // 半截文件不能留
        fileReceiver_->abort();
        delete fileReceiver_;
        fileReceiver_ = nullptr;
    }

    // 反向发送队列绑在文件通道会话上：host_ 销毁前先中止并解除映射。
    abortSenderToHolder();
    fileSessions_.clear();

    host_->stop();
    host_->deleteLater();   // 连同其 Session / 监听套接字一起销毁 -> 对端收到断开
    host_ = nullptr;

    emit logLine(QStringLiteral("已停止监听（断开 %1 个控制端）").arg(sessions.size()));
    emit statusText(tr("已停止监听"));
    notifyUi();
}

bool HostController::isListening() const
{
    return host_ && host_->isListening();
}

quint16 HostController::port() const
{
    return host_ ? host_->port() : 0;
}

// ---------------------------------------------------------------------------
// 会话事件
// ---------------------------------------------------------------------------

void HostController::handleAuthenticated(Session *session)
{
    const QString peer = peerName(session);
    // 带上会话号与握手耗时：排障时最常被问「到底连上没有、等了多久」。
    // 会话号是单调 id（不是指针），日志里的 #N 可以跨整份日志对得上。
    emit logLine(QStringLiteral("控制端已通过鉴权：%1（会话 #%2，握手 %3 ms）")
                     .arg(peer)
                     .arg(session ? session->id() : 0)
                     .arg(session ? session->ageMs() : 0));

    // ---- 远端文件 -> 落盘 ----
    ensureFileReceiver();

    if (session) {
        // ---- 远端输入 / 令牌 / 剪贴板 / 文件，全部从这一条出口分流 ----
        connect(session, &Session::frameReceived, this,
                [this, session](const Frame &frame) { handleSessionFrame(session, frame); });
    }

    if (streamer_) {
        // 「抓屏源」与「编码」是全局信息（整台机器一份），只在**第一个**目标接入时
        // 记一次：每个控制端都刷一遍的话，4 个控制端连进来就是同一段话刷 4 遍，
        // 后面的连接记录会被这几行挤走。
        const bool firstTarget = streamer_->targetCount() == 0;

        streamer_->addTarget(session);
        streamer_->start();

        if (firstTarget) {
            const QString info = streamer_->sourceInfo();
            if (!info.isEmpty())
                emit logLine(QStringLiteral("抓屏源：%1").arg(info));

            if (streamer_->codec() == StreamCodec::H264) {
                const QString encoder = streamer_->codecInfo();
                emit logLine(encoder.isEmpty()
                                 ? QStringLiteral("编码：H.264（编码器将在首帧时打开）")
                                 : QStringLiteral("编码：H.264 / %1").arg(encoder));
            } else {
                emit logLine(QStringLiteral("编码：裸帧 BGRA（未压缩）"));
            }
        }
    }

    // 音频：与画面扇出同一时刻接线（都在「已鉴权」之后）。
    // 采集只在**第一个**目标接入时起 —— 四个人分别接进来不该起停四次设备。
    // ⚠️ 遮挡期间例外：那时采集刚被特意停掉，这里若无条件拉起就成了
    // 「盖着黑布开始送声音」—— 而且事后只看到一行「控制端已通过鉴权」，极难联想。
    if (audio_) {
        const bool firstAudioTarget = (audio_->targetCount() == 0);
        audio_->addTarget(session);
        if (firstAudioTarget && audioCapturer_ && !curtainOn_ && !audioCapturer_->isRunning())
            audioCapturer_->startCapture();
    }

    // 多屏：把「有几块屏、现在在看哪块」告诉这个新接入的控制端。
    // 顺序无关（列表与画面各自独立），但必须**在鉴权之后** —— 之前发等于丢。
    // 发给所有会话而不是单个：a) 顺带校正其他人的视图；b) 屏可能刚插拔过。
    broadcastScreenList();

    // 协议 v11：遮挡期间新连入的会话补发遮挡状态（它没收到过进入遮挡时的那帧黑 IDR，
    // 也没有后面的画面帧；不补发就会停在「等待远程画面…」而不是「对方已开启隐私遮挡」）。
    if (curtainOn_ && session)
        session->sendFrame(static_cast<std::uint8_t>(FrameType::ScreenCurtain),
                           encodeScreenCurtain(true));

    notifyUi();
    emit statusText(tr("控制端已连接，正在推送画面"));
}

void HostController::handleRejected(Session *session)
{
    // 被拒的会话也会走「创建 -> 销毁」这一遭：顺手清掉它的身份记录，
    // 免得地址被下一个会话复用时查到这条陈旧映射。
    if (session) {
        tokenIds_.erase(session);
        rejectLogState_.erase(session);
    }

    const int count = host_ ? host_->sessions().size() : 0;
    const int max   = host_ ? host_->maxClients() : 0;
    if (host_ && count >= max) {
        emit logLine(QStringLiteral("有连接被拒绝：控制端数量已达上限（%1）").arg(max));
        emit statusText(tr("已拒绝：控制端已满"));
    } else {
        emit logLine(QStringLiteral("有连接因口令错误被拒绝 (DENY)"));
        emit statusText(tr("已拒绝：口令错误"));
    }
}

void HostController::handleDisconnected(Session *session)
{
    emit logLine(QStringLiteral("控制端断开"));

    // 若断开的是令牌持有者，令牌立即空出，供其他控制端请求。
    const bool wasHolder = session && tokenGate_.holds(tokenOf(session));
    if (wasHolder) {
        tokenGate_.remove(tokenOf(session));
        // 它的「抬起」再也送不到了 —— 有悬空的按下就补一针松开。
        releaseStuckInput(QStringLiteral("操作权持有者断开"));
        emit logLine(QStringLiteral("操作权持有者断开，操作权已释放"));
    }
    // 身份表也必须同步清掉：留着的话，新会话若落在同一地址会查到旧 id。
    if (session) {
        tokenIds_.erase(session);
        rejectLogState_.erase(session);
    }
    notifyUi();

    // 文件通道映射（正常情况下 HostServer 已先发 fileChannelClosed 并清理过一次）。
    const bool hadFileChannel = session && fileSessions_.erase(session) > 0;

    // 半截文件不能留：对端可能正好传到一半掉线。
    // ⚠️ 只收掉**断开这条连接自己那一份** —— 接收器按来源隔离，别连累别人。
    if (fileReceiver_)
        fileReceiver_->abort(session);

    // 反向发送：正在发给这个人的那一批也停掉（目标已经没了）。
    // 队列绑定的是文件通道会话（不是控制会话），所以还要看「本人是否持有者」
    // 与「本人是否曾有文件通道」——换人持有 / 断连都不会让旧批继续跑。
    if (wasHolder || hadFileChannel
        || (senderToHolder_ && senderToHolder_->session() == session))
        abortSenderToHolder();

    // 音频：先摘这一个目标；最后一个听的人走了就把采集停掉（把设备还回去）。
    if (audio_) {
        audio_->removeTarget(session);
        if (audio_->targetCount() == 0 && audioCapturer_)
            audioCapturer_->stopAndWait();
    }

    if (streamer_) {
        streamer_->removeTarget(session);
        if (streamer_->targetCount() == 0) {
            streamer_->stop();
            emit statusText(tr("控制端已断开，暂停推送"));
            return;
        }
    }
    emit statusText(tr("控制端已断开"));
}

void HostController::handleSessionFrame(Session *session, const Frame &frame)
{
    // ---- 心跳：只用来确认「对端还活着」，不写日志、**不回帧** ----
    // 发送侧由 HostServer 的统一定时器负责（3 s 一次），回帧纯属多余；
    // 两端都「收到就回」会形成无限乒乓，把轻量心跳变成帧风暴。
    if (frame.type == static_cast<std::uint8_t>(FrameType::Heartbeat))
        return;

    // ---- 协议 v9：文件相关帧只允许走文件通道；从控制通道发来一律忽略 ----
    // 否则控制端可绕过文件通道绑定/票据，直接把 FILE_* 或剪贴板清单塞进控制连接。
    if (isFileRelatedFrame(frame.type))
        return;

    // ---- 输入令牌帧 ----
    if (frame.type == static_cast<std::uint8_t>(FrameType::TokenReq)) {
        // 惰性过期可能正好在这一刻让出令牌 —— 被让出的那位必须和「定时器那条路」
        // 一样收到 TokenRelease，否则他界面还显示握着操作权、输入却被一律静默拒绝。
        TokenGate::Token expired = 0;
        const bool granted = tokenGate_.request(tokenOf(session), &expired);
        if (expired != 0)
            announceIdleRelease(expired);

        if (granted) {
            session->sendFrame(static_cast<std::uint8_t>(FrameType::TokenGrant));
            rejectLogState_.erase(session);
            emit logLine(QStringLiteral("已授予操作权：%1").arg(peerName(session)));
        } else {
            // 拒绝时**回一帧 TokenRelease** 当作「明确答复」。
            // 光拒绝不回答的话，控制端那头分不清「在途」还是「被拒」，
            // 只能一遍遍重问 —— 拒绝日志按会话限频，防止一次按键刷爆日志。
            session->sendFrame(static_cast<std::uint8_t>(FrameType::TokenRelease));
            logTokenReject(session, tokenGate_.isLocked()
                                        ? QStringLiteral("已锁定")
                                        : QStringLiteral("已有其他控制端持有"));
        }
        notifyUi();
        return;
    }
    if (frame.type == static_cast<std::uint8_t>(FrameType::TokenRelease)) {
        tokenGate_.release(tokenOf(session));
        // 令牌交出去了，后续按键不再从这条连接来 —— 悬空的按下要就地补掉。
        releaseStuckInput(QStringLiteral("控制端让出操作权"));
        emit logLine(QStringLiteral("控制端让出了操作权：%1").arg(peerName(session)));
        notifyUi();
        return;
    }

    // ---- 多屏：选屏是**请求**，答复一律是一份新的 SCREEN_LIST ----
    if (frame.type == static_cast<std::uint8_t>(FrameType::ScreenSelect)) {
        const auto index = decodeScreenSelect(frame.payload);
        if (!index)
            return;   // 坏载荷静默丢弃（与音频同规矩：不值得为它断连接）
        // 选屏改的是被控端**全局**状态（所有人的画面一起切走、强制换屏出 IDR），
        // 门槛与输入 / 剪贴板 / 文件一致：只有持操作权的那一端能切，观看者只能看。
        if (!tokenGate_.holds(tokenOf(session))) {
            emit logLine(QStringLiteral("选屏请求被拒：未持有操作权（第 %1 块）")
                             .arg(int(*index) + 1));
            // 请求必须有明确答复：回一份最新列表，把对方界面拉回真实状态。
            broadcastScreenList();
            return;
        }
        applyScreenSelect(*index);
        return;
    }

    // 剪贴板文本 —— 只认「持有输入令牌」的那个控制端发来的内容。
    // 少了这道门，任何连上的控制端都能往机主剪贴板里塞东西。
    // （CLIPBOARD_FILES 清单属文件相关帧，协议 v9 起只走文件通道，见上面的拦截。）
    if (frame.type == static_cast<std::uint8_t>(FrameType::ClipboardText)) {
        if (tokenGate_.holds(tokenOf(session)))
            emit clipboardFrameReceived(frame);
        return;
    }

    // 文本直送（协议 v7）：与键盘输入同级受令牌门控 —— 注入的是字符，
    // 同样是在对方机器上「打字」。不走注入节流：一帧文字只提交一次，
    // 且内容是用户明确发送的一段文本（不是高频键鼠流）。
    if (frame.type == static_cast<std::uint8_t>(FrameType::InputText)) {
        if (!tokenGate_.allowInput(tokenOf(session)))
            return;
        const auto text = decodeInputText(frame.payload);
        if (!text)
            return;   // 坏载荷静默丢弃（与选屏 / 音频同规矩）

        tokenGate_.touch(tokenOf(session));
        const bool ok = lanrdp::injectText(*text);
        if (ok) {
            ++injectedCount_;
        } else {
            ++injectFailedCount_;
            if (injectFailedCount_ == 1) {
                // 常见原因：焦点在管理员权限窗口，普通权限进程注入被 UIPI 拦下。
                emit logLine(
                    QStringLiteral("输入注入被系统拒绝（目标窗口权限更高？以管理员身份运行可解决）"));
            }
        }
        return;
    }

    if (frame.type != static_cast<std::uint8_t>(FrameType::InputEvent))
        return;

    // 令牌门控：只有持有令牌的控制端才能注入（4 控 1 仅 1 可输入）。
    if (!tokenGate_.allowInput(tokenOf(session)))
        return;

    const auto input = decodeInputEvent(frame.payload);
    if (!input)
        return;

    // 记一次「真实活动」，作为空闲自动让出的基准。
    // 纯鼠标移动**不算** —— 控制端的 MouseMove 是持续上报的，
    // 鼠标停在画面区轻微抖动就会不断续期，5 分钟永远到不了。
    if (input->kind != InputKind::MouseMove)
        tokenGate_.touch(tokenOf(session));

    // 注入节流：非释放类事件走令牌桶，桶空就丢。「抬起」永不受限 ——
    // 丢了抬起会让对端那个键一直按着不放。
    if (!isReleaseEvent(*input) && !takeInputToken()) {
        ++inputThrottledCount_;
        ++inputThrottleDroppedSinceLog_;
        if (!inputThrottleLogClock_.isValid()
            || inputThrottleLogClock_.elapsed() >= kInputThrottleLogIntervalMs) {
            emit logLine(QStringLiteral("输入事件过密：已限流丢弃 %1 次（上限 %2 次/秒）")
                             .arg(inputThrottleDroppedSinceLog_)
                             .arg(inputRatePerSec_));
            inputThrottleDroppedSinceLog_ = 0;
            inputThrottleLogClock_.start();
        }
        return;
    }

    const bool ok = lanrdp::injectEvent(*input, targetMonitorRect(), virtualDesktopRect());

    if (ok) {
        // 只记**注入成功**的按下：没进系统的那一针，系统那边本来就没按下，不用我们去松。
        // 键盘与鼠标各记一份 —— 断线时两者都要补（见 releaseStuckInput）。
        mouseButtonsDown_ = lanrdp::updatePressedMask(mouseButtonsDown_, *input);
        keysDown_         = lanrdp::updatePressedKeys(keysDown_, *input);
        ++injectedCount_;
        emit inputInjected(static_cast<int>(input->kind));
    } else {
        ++injectFailedCount_;
        if (injectFailedCount_ == 1) {
            // 常见原因：被操作的是管理员权限窗口，普通权限进程无法注入（UIPI）。
            emit logLine(
                QStringLiteral("输入注入被系统拒绝（目标窗口权限更高？以管理员身份运行可解决）"));
        }
    }
}

// ---------------------------------------------------------------------------
// 文件通道（协议 v9）
// ---------------------------------------------------------------------------

void HostController::handleFileChannelReady(Session *fileSession, Session *controlSession)
{
    if (!fileSession || !controlSession)
        return;

    fileSessions_[controlSession] = fileSession;

    // 文件通道的收帧 lambda 以**所属控制会话**为身份传入：
    // 权限按控制会话的令牌判，FileReceiver 的 Source 也用控制会话指针
    // —— 会话断开 / 令牌收回的既有清理全部天然覆盖文件通道。
    connect(fileSession, &Session::frameReceived, this,
            [this, controlSession](const Frame &frame) {
                handleFileChannelFrame(controlSession, frame);
            });

    emit logLine(QStringLiteral("文件通道已就绪（会话 #%1）").arg(controlSession->id()));
}

void HostController::handleFileChannelClosed(Session *fileSession, Session *controlSession)
{
    if (controlSession) {
        const auto it = fileSessions_.find(controlSession);
        if (it != fileSessions_.end() && (!fileSession || it->second == fileSession))
            fileSessions_.erase(it);

        // 入站半截文件丢掉（按来源隔离，只清这一个控制会话的）。
        if (fileReceiver_)
            fileReceiver_->abort(controlSession);
    }

    // 出站队列绑的是文件通道会话：通道断了就中止在途那一批。
    if (senderToHolder_ && senderToHolder_->session() == fileSession)
        abortSenderToHolder();

    emit logLine(QStringLiteral("文件通道已关闭（会话 #%1）")
                     .arg(controlSession ? controlSession->id() : 0));
}

void HostController::handleFileChannelRejected(Session *fileSession)
{
    Q_UNUSED(fileSession);
    // 文件通道被拒（票据无效 / 重复绑定 / 口令错）不能冒泡成控制端的「口令错/已满」，
    // 但必须留痕——否则「文件发不出去」在日志里找不到任何原因。
    emit logLine(QStringLiteral("文件通道连接被拒绝（票据无效、重复绑定或口令错误）"));
}

void HostController::handleFileChannelFrame(Session *controlSession, const Frame &frame)
{
    if (!controlSession)
        return;

    // 角色隔离：文件通道只认文件相关帧；其余帧（输入/令牌/心跳/画面…）一律忽略。
    if (!isFileRelatedFrame(frame.type))
        return;

    // 权限门控与剪贴板/文件落盘同级：只认持有输入令牌的控制会话。
    if (!tokenGate_.holds(tokenOf(controlSession)))
        return;

    if (frame.type == static_cast<std::uint8_t>(FrameType::ClipboardFiles)) {
        emit clipboardFrameReceived(frame);
        return;
    }

    // v11：FILE_RESULT —— 控制端对我方（被控端 → 持有者）发出文件的回执。
    // 转给反向发送队列；transferId 不匹配 / 不在等回执时由 FileSender 自己忽略。
    if (frame.type == static_cast<std::uint8_t>(FrameType::FileResult)) {
        const auto result = decodeFileResult(frame.payload);
        if (result && senderToHolder_)
            senderToHolder_->onResult(*result);
        return;
    }

    // FILE_HEADER / FILE_CHUNK / FILE_END / FILE_CANCEL → 接收器（Source = 控制会话）。
    ensureFileReceiver();
    if (fileReceiver_)
        fileReceiver_->onFrame(controlSession, frame);
}

// ---------------------------------------------------------------------------
// 客户端列表 / 令牌
// ---------------------------------------------------------------------------

HostController::UiState HostController::uiState() const
{
    UiState s;
    s.listening   = isListening();
    s.inputLocked = tokenGate_.isLocked();
    s.clientCount = clientCount();
    s.clients     = clients();
    s.framesSent        = framesSent();
    s.bytesSent         = bytesSent();
    s.injectedCount     = injectedCount_;
    s.injectFailedCount = injectFailedCount_;
    return s;
}

// 把当前快照推给 UI。跨线程连接会自动排队 ⇒ 这里就是「非阻塞地通知一次」。
// 凡是会改变状态 / 列表 / 统计的路径，收尾都要调一次。
void HostController::notifyUi()
{
    emit uiStateChanged(uiState());
}

// 把一段已编码好的剪贴板帧发给当前持令牌的控制端（无人持令牌就丢弃）。
// UI 侧不能自己干这件事：它既拿不到可靠的持有者指针，也不能碰本线程的 socket。
void HostController::sendClipboardFrame(const Frame &frame)
{
    if (Session *holder = holderSession())
        holder->sendFrame(frame);
}

// 反向发文件：机主那一侧的文件 → 正在操作本机的那一端。
//
// 门是「有人持令牌」。这不是对称照搬控制端那条规则（那边是「持有者才能往
// 被控端写」），而是这里唯一说得通的口径：没人操作时把机主的文件推给一个
// 只看着屏幕的人，等于绕过「谁在操作」这条线。
//
// `clipboardBatch` 决定发不发 `CLIPBOARD_FILES` 清单：剪贴板那批要靠清单让
// 对端「凑齐了写进剪贴板」，而机主手挑的那几个只是文件 —— 多带一帧清单会让
// 对方把它们塞进剪贴板，等于替对方改剪贴板。
bool HostController::startSendToHolder(const QStringList &paths, bool clipboardBatch,
                                       const QString &what)
{
    if (paths.isEmpty())
        return false;

    Session *holder = holderSession();
    if (!holder) {
        emit logLine(QStringLiteral("%1的 %2 个文件没有发出去：当前没有控制端在操作本机")
                         .arg(what)
                         .arg(paths.size()));
        emit statusText(tr("没有控制端在操作本机，文件没有发出去"));
        return false;
    }

    // 协议 v9：文件只走持有者的文件通道；文件通道尚未就绪（或已断开）时不发。
    Session *file = host_ ? host_->fileSessionFor(holder) : nullptr;
    if (!file) {
        emit logLine(QStringLiteral("文件通道尚未就绪，请稍后重试"));
        emit statusText(tr("文件通道尚未就绪，请稍后重试"));
        return false;
    }

    if (!senderToHolder_) {
        senderToHolder_ = new FileSendQueue(this);
        connect(senderToHolder_, &FileSendQueue::started, this,
                &HostController::fileSendStarted);
        connect(senderToHolder_, &FileSendQueue::progress, this,
                &HostController::fileSendProgress);
        connect(senderToHolder_, &FileSendQueue::finished, this,
                &HostController::fileSendFinished);
        connect(senderToHolder_, &FileSendQueue::logMessage, this, &HostController::logLine);
        connect(senderToHolder_, &FileSendQueue::skippedEmptyFiles, this,
                [this](int count, bool anyLeft) {
                    const QString text =
                        anyLeft ? tr("已跳过 %1 个空文件（0 字节无法传输）").arg(count)
                                : tr("没有可发送的文件：选中的都是空文件（已跳过 %1 个）").arg(count);
                    emit logLine(text);
                    emit statusText(text);
                });
    }

    // 换人持有 ⇒ 上一批立刻中止（`setSession` 内部 abort），不让它继续发给新人。
    // 绑定到**文件通道会话**（协议 v9），控制会话只承载控制类帧。
    senderToHolder_->setSession(file);
    senderToHolder_->setRateLimitBytesPerSecond(sendRateBytesPerSec_);
    return clipboardBatch ? senderToHolder_->enqueueClipboardBatch(paths)
                          : senderToHolder_->enqueue(paths);
}

void HostController::cancelSendToHolder()
{
    Q_ASSERT_X(thread() == QThread::currentThread(), "HostController::cancelSendToHolder",
               "must run on the controller's own thread (GUI must go through postToHost)");
    if (senderToHolder_)
        senderToHolder_->cancel();
}

void HostController::setSendRateLimitBytesPerSecond(quint64 bytesPerSec)
{
    Q_ASSERT_X(thread() == QThread::currentThread(),
               "HostController::setSendRateLimitBytesPerSecond",
               "must run on the controller's own thread (GUI must go through postToHost)");
    sendRateBytesPerSec_ = bytesPerSec;
    if (senderToHolder_)
        senderToHolder_->setRateLimitBytesPerSecond(bytesPerSec);
}

bool HostController::sendClipboardFilesToHolder(const QStringList &paths)
{
    return startSendToHolder(paths, true, QStringLiteral("剪贴板里"));
}

bool HostController::sendFilesToHolder(const QStringList &paths)
{
    return startSendToHolder(paths, false, QStringLiteral("要发"));
}

void HostController::abortSenderToHolder()
{
    if (!senderToHolder_)
        return;
    senderToHolder_->abort();
    senderToHolder_->setSession(nullptr);
}

QVector<HostController::ClientInfo> HostController::clients() const
{
    QVector<ClientInfo> out;
    if (!host_)
        return out;

    const QVector<Session *> sessions = host_->sessions();
    out.reserve(sessions.size());
    for (Session *s : sessions) {
        ClientInfo info;
        info.sessionId = s->id();
        info.peer      = peerName(s);
        // ⚠️ 这里**不能**走 tokenOf()：它是惰性分配的写操作，会改动身份表 ——
        // 而本函数是个「读快照」的查询，顺手改状态既违反直觉，也让本函数无法是 const。
        info.isHolder = isHolderOf(s);
        out.push_back(info);
    }
    return out;
}

int HostController::clientCount() const
{
    return host_ ? host_->sessions().size() : 0;
}

void HostController::dropClient(quint64 sessionId)
{
    if (host_)
        host_->dropClient(sessionId);   // 走 clientDisconnected -> 刷新 + 释放令牌
}

void HostController::dropAllClients()
{
    if (host_)
        host_->dropAllClients();
}

bool HostController::inputLocked() const
{
    return tokenGate_.isLocked();
}

Session *HostController::holderSession() const
{
    return sessionOfToken(tokenGate_.holder());
}

// 收回远程输入权。
// 三段式顺序不能反：① 先上锁 ② 再摘掉持有者 ③ 最后通知对端。
// 反过来（先释放）会留一个「刚释放 -> 对方 request -> 又拿到」的竞态窗口，
// 功能会时灵时不灵 —— 这正是「只 release 不 lock」不能用的原因。
void HostController::takeInput()
{
    tokenGate_.lock();

    Session *holder = holderSession();
    tokenGate_.release(tokenOf(holder));
    // 收回时对方可能正按着鼠标 —— 补一针松开，别把被控端卡在按下态。
    releaseStuckInput(QStringLiteral("收回操作权"));
    // 正在发给他的那批文件也停下：对方已经不在操作了，剩下的帧会被它按门拒收。
    abortSenderToHolder();
    if (holder)
        holder->sendFrame(static_cast<std::uint8_t>(FrameType::TokenRelease));

    if (holder)
        emit logLine(QStringLiteral("已收回操作权并锁定（原持有者：%1）").arg(peerName(holder)));
    else
        emit logLine(QStringLiteral("已锁定（当前没有控制端持有操作权）"));
    emit statusText(tr("已锁定：控制端暂时无法操作本机"));

    notifyUi();
}

void HostController::unlockInput()
{
    tokenGate_.unlock();
    emit logLine(QStringLiteral("已恢复，控制端可以再次申请操作本机"));
    emit statusText(tr("已恢复：控制端可以重新申请操作"));
    notifyUi();
}

// 隐私遮挡：停发帧 + 停声音 + 收回操作权。本机那层黑窗不在这里 —— 那是 UI 的事，
// 而这两件必须落在宿主线程：推流器与令牌门都只归这条线程管。
void HostController::setPrivacyCurtain(bool on)
{
    if (curtainOn_ == on)
        return;   // 幂等：热键点两下 / 菜单与热键同一拍，都不该翻回去

    curtainOn_ = on;

    if (on) {
        // 「本来就锁着」要记下来 —— 否则退出遮挡时会替机主做了一次它没要求的解锁。
        curtainLockedInput_ = !tokenGate_.isLocked();
        if (curtainLockedInput_)
            takeInput();   // 复用现成三段式：补松开 / 通知对端 / 落日志

        if (streamer_)
            streamer_->setCurtain(true);   // v11：合成一帧纯黑 IDR 后停流

        // 先把遮挡状态广播出去（状态帧先于那帧黑 IDR 到达：黑帧还在生产者线程编）。
        broadcastScreenCurtain(true);

        // 音频是**另一条独立线**（AudioCapturer → AudioStreamer），setPaused 管不到它。
        // 只停画面不停声音等于「捂住眼睛没捂住嘴」：对方听得出机主在放什么。
        if (audioCapturer_ && audioCapturer_->isRunning()) {
            audioCapturer_->stopAndWait();   // 有界（run() 最长阻塞 50 ms）
            emit logLine(QStringLiteral("音频采集已暂停（遮挡期间不送声音）"));
        }

        emit logLine(QStringLiteral("已遮挡：本机屏幕变黑，对方画面已黑屏，操作权已收回"));
        emit statusText(tr("已遮挡：对方画面已黑屏、听不到声音，也无法操作本机"));
        if (!isListening())
            emit logLine(QStringLiteral("当前没有在监听：遮挡只盖住本机屏幕"));
    } else {
        if (streamer_)
            streamer_->setCurtain(false);   // 内部 dropEncoder() ⇒ 下一帧是 IDR
        broadcastScreenCurtain(false);

        if (curtainLockedInput_) {
            unlockInput();
            curtainLockedInput_ = false;
        }

        // 遮挡期间可能有人连进来（那时采集被挡着没起），恢复时把设备还回去 ——
        // 否则要等下一个控制端接入才出声，而那时可能一直没人来。
        if (audio_ && audioCapturer_ && audio_->targetCount() > 0 && !audioCapturer_->isRunning()) {
            audioCapturer_->startCapture();
            emit logLine(QStringLiteral("音频采集已恢复"));
        }

        emit logLine(QStringLiteral("已解除遮挡：继续推送画面（含声音）"));
        emit statusText(tr("已恢复：控制端可以重新申请操作"));
    }

    notifyUi();
}

// 空闲让出后的善后：通知本人 + 补发松开 + 记一行日志。
// 两条触发路径（低频定时器 / 有人来抢时的惰性判定）共用这一份。
void HostController::announceIdleRelease(TokenGate::Token expired)
{
    // expireIfIdle() 已经把持有者清空了，所以这里用返回的**身份**反查会话 ——
    // 不能再去问 holderSession()（那时它只会返回 nullptr）。
    Session *idle = sessionOfToken(expired);
    if (idle)
        idle->sendFrame(static_cast<std::uint8_t>(FrameType::TokenRelease));

    // 人走了但可能还按着鼠标（最后一条事件是「按下」）—— 补一针松开。
    releaseStuckInput(QStringLiteral("空闲自动让出操作权"));

    // 他不再是持有者了，正在发给他的那批文件也停（对端会按门拒收剩下的帧）。
    abortSenderToHolder();

    emit logLine(QStringLiteral("控制端 %1 已空闲 %2（纯鼠标移动不算操作），自动让出操作权")
                     .arg(idle ? peerName(idle) : QStringLiteral("（已断开）"),
                          humanDuration(TokenGate::kIdleTimeoutMs)));
}

// 没人来请求时状态不会自己更新，只有这个低频定时器才能把
// 「持有者人走了、但 TCP 连接还活着」的令牌收回来并刷新列表显示。
void HostController::onIdleCheck()
{
    const TokenGate::Token expired = tokenGate_.expireIfIdle();
    if (expired == 0)
        return;

    announceIdleRelease(expired);
    notifyUi();
}

TokenGate::Token HostController::tokenOf(Session *s)
{
    if (!s)
        return 0;   // 0 = 无效身份（TokenGate 一律拒）

    const auto it = tokenIds_.find(s);
    if (it != tokenIds_.end())
        return it->second;

    const TokenGate::Token id = tokenGate_.issue();
    tokenIds_.emplace(s, id);
    return id;
}

// 「这个会话此刻是不是令牌持有者」——纯读，不改身份表（见 clients() 的说明）。
bool HostController::isHolderOf(Session *s) const
{
    if (!s)
        return false;
    const TokenGate::Token holder = tokenGate_.holder();
    if (holder == 0)
        return false;
    const auto it = tokenIds_.find(s);
    return it != tokenIds_.end() && it->second == holder;
}

Session *HostController::sessionOfToken(TokenGate::Token t) const
{
    if (t == 0)
        return nullptr;
    for (const auto &pair : tokenIds_) {
        if (pair.second == t)
            return pair.first;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 编码 / 文件 / 统计
// ---------------------------------------------------------------------------

void HostController::setCodec(bool useH264, int bitrateBps)
{
    // 写访问器 = 必须在本对象所属线程调用（GUI 侧走 `MainWindow::postToHost`）。
    Q_ASSERT_X(thread() == QThread::currentThread(), "HostController::setCodec",
               "must run on the controller's own thread (GUI must go through postToHost)");
    useH264_ = useH264;
    bitrate_ = bitrateBps;
    applyCodec();
}

void HostController::setPreviewEnabled(bool on)
{
    Q_ASSERT_X(thread() == QThread::currentThread(), "HostController::setPreviewEnabled",
               "must run on the controller's own thread (GUI must go through postToHost)");

    previewEnabled_ = on;
    // 抓屏路径要跟着切：预览画的就是 frameCaptured 那张 QImage，
    // 而快速路径（NV12 直出）根本不建 QImage。
    if (streamer_)
        streamer_->setPreviewImageRequired(on);
}

void HostController::setGpuConversionEnabled(bool on)
{
    Q_ASSERT_X(thread() == QThread::currentThread(), "HostController::setGpuConversionEnabled",
               "must run on the controller's own thread (GUI must go through postToHost)");

    gpuConversionEnabled_ = on;
    // 只影响抓屏那一段：编码器、socket、令牌都不受影响，所以随时可切、不必重连。
    if (streamer_)
        streamer_->setGpuConversionEnabled(on);
}

void HostController::applyCodec()
{
    if (!streamer_)
        return;

    // 编码帧率跟着抓屏间隔走。
    const int fps = qMax(1, 1000 / qMax(1, streamer_->intervalMs()));
    streamer_->setH264Params(fps, bitrate_, /*gopSeconds=*/2);
    streamer_->setCodec(useH264_ ? StreamCodec::H264 : StreamCodec::RawFrames);
}

void HostController::setReceiveDir(const QString &dir)
{
    // 写访问器 = 必须在本对象所属线程调用（GUI 侧走 `MainWindow::postToHost`）。
    Q_ASSERT_X(thread() == QThread::currentThread(), "HostController::setReceiveDir",
               "must run on the controller's own thread (GUI must go through postToHost)");
    if (dir.isEmpty())
        return;
    receiveDir_ = dir;
    if (fileReceiver_)
        fileReceiver_->setDownloadDir(dir);
}

void HostController::ensureFileReceiver()
{
    if (fileReceiver_) {
        fileReceiver_->setDownloadDir(receiveDir_);
        return;
    }

    fileReceiver_ = new FileReceiver(receiveDir_, this);

    // 事件与数字往下送，文案 / 进度条由 UI 侧做（本类不碰界面）。
    connect(fileReceiver_, &FileReceiver::started, this,
            [this](FileReceiver::Source, const QString &name, quint64 total) {
                emit fileStarted(name, total);
            });
    connect(fileReceiver_, &FileReceiver::progress, this,
            [this](FileReceiver::Source, quint64 received, quint64 total) {
                emit fileProgress(received, total);
            });
    connect(fileReceiver_, &FileReceiver::finished, this,
            [this](bool ok, const QString &path, const QString &message) {
                emit fileReceived(ok, path, message);
            });

    // v11：接收端每个终态经**所属控制会话的文件通道**回一帧 FILE_RESULT。
    // Source 在生产里就是控制会话指针（见 handleFileChannelFrame 的 onFrame 调用）。
    connect(fileReceiver_, &FileReceiver::resultReady, this,
            [this](FileReceiver::Source from, std::uint32_t transferId, bool ok,
                   const QString &reason) {
                if (!from)
                    return;
                Session *control = const_cast<Session *>(static_cast<const Session *>(from));
                const auto it = fileSessions_.find(control);
                if (it == fileSessions_.end() || !it->second)
                    return;
                FileResult result;
                result.transferId = transferId;
                result.ok         = ok;
                result.reason     = reason;
                it->second->sendFrame(static_cast<std::uint8_t>(FrameType::FileResult),
                                      encodeFileResult(result));
            });
}

QRect HostController::targetMonitorRect() const
{
    // 优先用「实际被抓的那块屏」：多显示器时归一化坐标必须还原到同一块屏，
    // 否则远程光标会跑到另一台显示器上。
    if (streamer_) {
        const QRect captured = streamer_->capturedRect();
        if (captured.isValid() && !captured.isEmpty())
            return captured;
    }

    // 退化情形（还没抓到首帧）：用虚拟桌面。
    // 注意不能改用 QScreen::geometry()——那是 Qt 逻辑像素，而 SendInput 与
    // DXGI 都用物理像素，本进程是 Per-Monitor DPI Aware，两者相差一个缩放比。
    return virtualDesktopRect();
}

quint64 HostController::framesSent() const
{
    return streamer_ ? streamer_->framesSent() : 0;
}

quint64 HostController::bytesSent() const
{
    return streamer_ ? streamer_->bytesSent() : 0;
}

QString HostController::sourceInfo() const
{
    return streamer_ ? streamer_->sourceInfo() : QString();
}

QString HostController::codecInfo() const
{
    return streamer_ ? streamer_->codecInfo() : QString();
}

bool HostController::audioCaptureRunning() const
{
    return audioCapturer_ && audioCapturer_->isRunning();
}

QString HostController::audioInfo() const
{
    if (!audio_ || !audio_->hasFormat())
        return QString();
    const AudioFormat format = audio_->format();
    // 只用于日志的格式描述，不走翻译。
    return QStringLiteral("%1 Hz / %2 声道").arg(format.sampleRate).arg(format.channels);
}

// ---------------------------------------------------------------------------
// 多屏（协议 v5）
// ---------------------------------------------------------------------------

QVector<ScreenInfo> HostController::currentScreens()
{
    QVector<ScreenInfo> screens;
    for (const MonitorInfo &monitor : ScreenCapturer::enumerateOutputs()) {
        ScreenInfo info;
        info.x       = monitor.rect.x();
        info.y       = monitor.rect.y();
        info.width   = static_cast<quint32>(monitor.rect.width());
        info.height  = static_cast<quint32>(monitor.rect.height());
        info.primary = monitor.isPrimary;
        screens.append(info);
    }
    return screens;
}

int HostController::screenCount() const
{
    return currentScreens().size();
}

int HostController::screenOutputIndex() const
{
    // 抓屏器已经真的抓过一帧 ⇒ 它报的 index 就是事实（含「请求那块屏不在了、
    // 已回落主屏」这种情况 —— ScreenCapturer 回落后会把真实 index 报上来）。
    if (streamer_ && streamer_->outputIndex() >= 0)
        return streamer_->outputIndex();

    // 还没抓过（刚启动监听 / 刚连上）：报主屏 —— 抓屏器第一次初始化就是往主屏去的。
    const QVector<ScreenInfo> screens = currentScreens();
    for (int i = 0; i < screens.size(); ++i) {
        if (screens.at(i).primary)
            return i;
    }
    return screens.isEmpty() ? -1 : 0;
}

void HostController::broadcastScreenList()
{
    if (!host_)
        return;

    ScreenList list;
    list.screens = currentScreens();
    if (list.screens.isEmpty())
        return;   // 一块屏都列不出来：encodeScreenList 会拒发，不必白跑一趟

    int current = screenOutputIndex();
    if (current < 0 || current >= list.screens.size())
        current = 0;
    list.current = static_cast<quint8>(current);

    const QByteArray payload = encodeScreenList(list);
    if (payload.isEmpty())
        return;

    for (Session *session : host_->sessions()) {
        if (session)
            session->sendFrame(static_cast<std::uint8_t>(FrameType::ScreenList), payload);
    }
}

void HostController::broadcastScreenCurtain(bool on)
{
    if (!host_)
        return;

    const QByteArray payload = encodeScreenCurtain(on);
    if (payload.isEmpty())
        return;

    for (Session *session : host_->sessions()) {
        if (session)
            session->sendFrame(static_cast<std::uint8_t>(FrameType::ScreenCurtain), payload);
    }
}

void HostController::applyScreenSelect(quint8 index)
{
    const QVector<ScreenInfo> screens = currentScreens();

    if (index >= screens.size()) {
        // 那块屏不在了（插拔 / 枚举顺序变了 / 控制端手上是旧列表）。
        // **不改状态**，但仍要回一份新列表 —— 请求必须有明确答复，
        // 否则控制端界面会一直勾在一块不存在的屏上。
        emit logLine(QStringLiteral("收到无效的选屏请求（第 %1 块，当前共 %2 块），已忽略")
                         .arg(index + 1)
                         .arg(screens.size()));
    } else {
        const int previous = screenOutputIndex();
        if (streamer_) {
            streamer_->setOutputIndex(index);   // 同值不去抖；换屏会强制 IDR
            if (previous != index) {
                // 全局一块屏：所有控制端看到的都是同一块，日志只记一行（谁切的都一样）。
                emit logLine(QStringLiteral("切换到第 %1 块屏（%2×%3）")
                                 .arg(index + 1)
                                 .arg(screens.at(index).width)
                                 .arg(screens.at(index).height));
                emit statusText(tr("已切换画面来源：第 %1 块屏").arg(index + 1));
            }
        }
    }

    // 成败都广播：控制端不做本地推测，一律以最新这份为准。
    broadcastScreenList();
}

} // namespace lanrdp
