#pragma once

#include "host/H264Encoder.h"
#include "host/ScreenCapturer.h"   // CaptureStatus（抓帧结果）

#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QRect>
#include <QString>
#include <QVector>

#include <QHash>
#include <QSet>

#include <functional>
#include <memory>

class QTimer;

namespace lanrdp {

class Session;
class ScreenCapturer;

// 画面编码方式
enum class StreamCodec
{
    RawFrames,   // 裸 BGRA（SCREEN_FRAME_RAW）
    H264,        // Media Foundation H.264（SCREEN_FRAME_H264）
};

// 抓屏 -> 编码 -> 扇出到多条 Session 的定时推送器。
//
// 编码方式由 setCodec() 选择；H.264 走不通时（编码器打不开）自动退回裸帧，
// 保证画面不会因为压缩器不可用而整个断掉。
class ScreenStreamer : public QObject
{
    Q_OBJECT

public:
    // 帧源：返回 Ok 表示拿到新帧；未设置时使用内置 DXGI 抓屏。
    // 注入式设计让单元测试无需真实桌面即可验证分发链路。
    // 返回类型由 bool 升级为 CaptureStatus —— 测试（和内置抓屏）必须能区分
    // 「桌面无变化」「可恢复失效」「其他失败」三种情况，否则自愈路径无法被断言。
    using FrameSource = std::function<CaptureStatus(QImage *)>;

    explicit ScreenStreamer(QObject *parent = nullptr);
    ~ScreenStreamer() override;

    // 抓屏器「创建即失败」时该报哪种状态。抽成静态纯函数是为了能直接单测
    // （真实 DXGI 初始化在无桌面会话的测试环境里根本走不到那一步）。
    // recoverable=true ⇒ RecoverableLost（限频重试、不停流）；否则 Failed。
    static CaptureStatus captureStatusForInitFailure(bool recoverable);

    void setIntervalMs(int ms);
    int  intervalMs() const { return intervalMs_; }

    void setSource(FrameSource source);

    // 自适应码率：测试 / 外部可注入「发送队列积压」来源（默认空 =
    // 读真实 targets 的 socket pendingBytes）。返回积压字节数。测试用它模拟链路
    // 卡顿，无需真的慢 socket。
    void setPendingSource(std::function<qint64()> source);

    // 编码方式。切到 H264 后编码器在首帧时惰性创建。
    void        setCodec(StreamCodec codec);
    StreamCodec codec() const { return codec_; }

    // H.264 参数（码率单位 bit/s；gopSeconds<=0 表示用编码器默认值）
    void setH264Params(int fps, int bitrateBps, int gopSeconds);

    // 当前自适应后的码率（首帧后 = 用户设的码率；之后随积压升降）。
    int adaptiveBitrate() const;

    // 实际正在使用的编码器名；未启用 H.264 或初始化失败时为空串。
    QString codecInfo() const;

    // 编码器有一条「要让人看见」的说明（目前唯一来源 = 编码器没提供 ICodecAPI，
    // 于是码率与强制关键帧都下发不了）。空串 = 没有。首次产生时会发 codecNote() 信号。
    QString codecNote() const { return codecNote_; }

    // 是否真的在用 H.264 编码（开启后编码器创建成功才为 true）
    bool h264Active() const { return encoder_ != nullptr; }

    // **实际**在用的编码。H.264 一旦编码失败就永久降级为裸帧，
    // 所以这里可能比 codec() 更保守。
    StreamCodec effectiveCodec() const
    {
        return encoder_ ? StreamCodec::H264 : StreamCodec::RawFrames;
    }

    void addTarget(Session *session);
    void removeTarget(Session *session);
    void clearTargets();
    int  targetCount() const { return targets_.size(); }

    // ---- 多屏：选哪块输出 ----
    // 换屏 = 作废抓屏器（下个 tick 走 captureFrame 的惰性重建，与 ACCESS_LOST 同一条路径）
    // + 强制关键帧。传 -1 = 回到「主屏优先」。
    // 值没变时是空操作 —— 用户连点同一块屏不该反复重建抓屏器 / 刷 IDR。
    // ⚠️ 换屏**必须**强制 IDR：两块屏分辨率相同时编码器不会重建，
    // 不强制就要花屏到下一个自然关键帧（默认 GOP 2 s）。
    void setOutputIndex(int index);
    int  outputIndex() const { return outputIndex_; }

    // 让**下一帧**成为关键帧（只对 H.264 有意义；裸帧路径本来就是全帧）。
    // 新观看者接入时内部已自动调过一次，外部需要它的场合是「控制端主动重同步」。
    void requestKeyframe();

    // 是否还有「待兑现的强制关键帧」请求（诊断 / 测试用）。
    bool keyframeRequested() const { return forceKeyframe_; }

    // 该目标是否正「等一个新的关键帧」（诊断 / 测试用）。
    //
    // 它为真表示这个目标因背压漏掉过帧，参考链已断；在收到一个 IDR 之前
    // 一律不放行 —— 放行 P 帧的后果是解码端花屏到下一个自然关键帧。
    bool targetAwaitsKeyframe(Session *session) const
    {
        return awaitingKeyframe_.contains(session);
    }

    // 当前生效的积压上限（按实际编码方式与码率派生）。
    //
    // 对外可见是有用的：它把「8 MB」这种无口径的常量换成了「对端最多落后多少」，
    // 日志与诊断都该按这个口径说话。
    qint64 pendingLimitBytes() const;

    // 累计「因慢目标而主动请求 IDR」的次数（诊断 / 测试用）。
    // 与新目标接入时的自动请求分开计 —— 两者语义不同，混在一起就分不清
    // 「是有人新连进来」还是「有人在掉队」。
    int keyframeRequestCount() const { return keyframeRequestCount_; }

    void start();
    void stop();
    bool isRunning() const;

    // 暂停推流（隐私遮挡用）：**不抓帧、不发帧**，对端自然定格在最后一帧 ——
    // `ScreenRenderer` 一旦有过帧就一直画最后一张，所以「定格」不需要任何协议配合。
    //
    // 恢复时强制重建编码器（⇒ 下一帧是 IDR）：不这么做控制端要花屏到下一个
    // 自然关键帧，而遮挡解除的那一刻正是机主最希望「对方立刻看清」的时刻。
    // 暂停期间连抓屏器都不碰（不是「抓了但不发」）—— 省 CPU 只是顺带，
    // 主要是别让暂停的这段时间悄悄积累一堆没人要的帧。
    void setPaused(bool paused);
    bool isPaused() const { return paused_; }

    quint64 framesSent() const { return framesSent_; }
    quint64 bytesSent() const { return bytesSent_; }
    void    resetStats();

    // ---- 性能打点（默认关）----
    //
    // 只读计时器，**不改变任何行为**。打开后每 kProfileSamples 个有效帧（抓屏成功
    // 的拍）汇总一行，经 perfSample() 发出：抓屏 / 色彩转换 / 编码 / 扇出各段的
    // p50 与 p95，外加拍间隔与每拍注入事件数。
    //
    // 存在的理由只有一个：4K 下单拍实测 ≈45 ms，而「帧率能不能从
    // 10 提到 20」完全取决于这 45 ms 里谁最贵 —— 编码贵只能上硬编，转换贵才值得
    // 做 GPU NV12。不打点就只能猜，而两条路的成本差 3 倍。
    //
    // 默认值来自构造时的环境变量 `LANRDP_PERF=1`（运行时开关，不必改代码）。
    void setProfilingEnabled(bool on);
    bool profilingEnabled() const { return profiling_; }

    // 「本机预览要一张 QImage」= 抓屏走老路（先出 QImage，再转 NV12）。
    // 默认 false ⇒ H.264 路径走 captureNv12 的快速路径（少一次 33 MB 往返）。
    // ⚠️ 预览开着时**必须**关掉快速路径：`frameCaptured` 送的就是那张 QImage。
    // 预览是诊断功能，为它多花 12 ms 可以接受；主链路不能被它拖慢。
    void setPreviewImageRequired(bool on);
    bool previewImageRequired() const { return previewImageRequired_; }

    // 设置里的「使用显卡做色彩转换」。默认开；关掉只是慢，画面不变。
    // 与预览开关不同，这一项**随时可切**：抓屏器不用重建，下一帧就生效。
    void setGpuConversionEnabled(bool on);
    bool gpuConversionEnabled() const { return gpuConversionEnabled_; }

    // 注入计数器来源（打点用，与 setPendingSource 同一注入手法）。返回**累计**
    // 注入事件数；样本里报「每拍平均注入几个」。空 = 不报这一项。
    // 用途：区分「帧率低」和「注入堆在拍之间」两种不同的卡 —— 后者才是拆线程的依据。
    void setInjectedCounter(std::function<quint64()> counter);

    // 抓屏源描述（内置 DXGI 抓屏初始化成功后才有效）
    QString sourceInfo() const;

    // ---- 远端光标（协议 v8）----
    // 测试 / 外部注入光标来源（返回 false = 本拍没有状态）。空 = 读内置抓屏器。
    using CursorSource = std::function<bool(CursorSnapshot *)>;
    void setCursorSource(CursorSource source);

    // 被抓显示器在屏幕坐标系中的矩形；尚未抓到首帧时返回空矩形。
    // 注入端用它把控制端的归一化坐标还原到正确的显示器上。
    QRect capturedRect() const;

signals:
    void frameCaptured(const QImage &frame);  // 被控端本地预览用（仅 QImage 路径）
    // 帧尺寸（状态栏的分辨率口径）。**与 frameCaptured 无关**：NV12 快速路径
    // 不产出 QImage，尺寸只能单独报，否则状态栏在正常使用时永远是空的。
    void frameSizeChanged(QSize size);
    // 抓屏路径的一条说明（如「显卡色彩转换已启用 / 已降级」）。只在首次产生时发一次。
    void captureNote(const QString &note);
    void failed(const QString &error);
    void codecFallback(const QString &reason);  // H.264 不可用，已退回裸帧
    // 编码器能力受限的非致命说明（如没有 ICodecAPI）。只在首次产生时发一次。
    void encoderNote(const QString &note);

    // 某个目标积压持续超过硬上限，已停止向它推帧（上层可据此决定断开连接）。
    // 每目标独立触发，不影响其他目标。
    void targetCongested(lanrdp::Session *session, const QString &reason);

    // 抓屏**暂时**中断 / 已自行恢复。只在状态跳变点发一次（不刷屏）。
    // 与 failed 的区别：failed = 已放弃并停流；这两个 = 流还在，正在重试 / 已自愈。
    void captureInterrupted(const QString &reason);
    void captureResumed();

    // 性能样本（一行文本，已格式化）。只有 profiling_ 打开时才发。
    // ⚠️ 不走 qWarning：全仓没有 qInstallMessageHandler，qWarning 只到 stderr，
    // **不进** lanrdp.log —— 那正是事后唯一能看到它的地方。
    void perfSample(const QString &line);

private slots:
    void onTick();

private:
    CaptureStatus captureFrame(QImage *out, QString *error);
    // 直接产出紧凑 NV12（显卡可用则走显卡）。自定义帧源（测试）仍按 QImage 转。
    CaptureStatus captureFrameNv12(QByteArray *out, int *width, int *height, QString *error);
    // 惰性创建内置抓屏器。返回 false 时 *status 就是该上报的抓屏状态。
    bool ensureCapturer(CaptureStatus *status, QString *error);
    // 抓屏失败后作废抓屏器（下个 tick 惰性重建），把状态与原因原样回给调用方
    CaptureStatus dropCapturerAndReport(CaptureStatus status, const QString &captureError,
                                       QString *error);
    void dropEncoder();

    // 一次抓帧失败后的处置（限频重试 / 可恢复失效永不放弃 / 其他失败连续 N 次才停）
    void handleCaptureFailure(CaptureStatus status, const QString &error);

    // 每 tick 的积压自适应（调码率 / 间隔）
    void applyAdaptiveStep();
    // 内部改抓帧间隔（不更新基准间隔）
    void applyIntervalMs(int ms);

    // 该目标此刻是否允许推帧（积压未超硬上限）。超标时记下「首次超标时刻」，
    // 持续到上限即记入待移除列表。
    bool targetAcceptsFrame(Session *session);
    // 巡检所有目标的积压状态并移除「持续超标」的。**与是否产出新帧无关** ——
    // 桌面静止时可能连续多 tick 拿不到新帧，只在发帧处判会让卡死的目标长期不被发现。
    void checkCongestion();
    // 遍历结束后统一移除「持续超标」的目标并发 targetCongested
    void dropCongestedTargets();

    // 把一段现成的紧凑 NV12 编成 H.264（快速路径的正路：不再经过 QImage）
    bool encodeH264Nv12(const QByteArray &nv12, int width, int height,
                        QVector<H264EncodedFrame> *out, QString *error);

    // 把编码出的若干单元扇出给所有目标
    void sendH264Units(const QVector<H264EncodedFrame> &units, int width, int height);

    // 把一帧 BGRA 编成 H.264（内部完成 BGRA->NV12）；编码器有延迟，可能没有产出。
    bool encodeH264(const QImage &frame, QVector<H264EncodedFrame> *out, QString *error);

    // 一拍的分段耗时（微秒）。只在 profiling_ 为真时被填写。
    struct TickProfile
    {
        qint64 captureUs = 0;   // 抓屏（含 AcquireNextFrame 等待）
        qint64 convertUs = 0;   // BGRA -> NV12
        qint64 encodeUs  = 0;   // MF encodeFrame（含流水线等待）
        qint64 sendUs    = 0;   // 序列化 + 扇出到各 Session
        qint64 periodUs  = 0;   // 距上一拍的间隔（tick 有没有被别的活拖后）
        qint64 injected  = 0;   // 本拍期间注入的事件数

        qint64 totalUs() const { return captureUs + convertUs + encodeUs + sendUs; }
    };

    // 一拍收尾：攒够 kProfileSamples 就汇总一行并发 perfSample()。
    void profileTickSnapshot();

    // ---- 远端光标（协议 v8）----
    // 抓帧成功后拉一次光标状态：位置 / 可见性变了发 CURSOR_POS，形状版本变了发 CURSOR_SHAPE。
    void pollCursor();
    // 给刚接入的目标补发当前光标状态（桌面静止没有新帧时也立刻能看到指针）。
    void syncCursorToNewTargets();
    // 清空「已广播」的跟踪状态。hideRemote=true 时先向旧观众发一帧「不可见」。
    void resetCursorState(bool hideRemote);

    std::function<bool(CursorSnapshot *)> cursorSource_;
    bool        cursorPosKnown_ = false;   // 已向观众广播过有效位置
    bool        cursorVisible_  = false;
    quint16     cursorNx_       = 0;
    quint16     cursorNy_       = 0;
    quint32     cursorShapeRev_ = 0;       // 已广播的形状版本（0 = 尚无）
    QByteArray  cursorShapeCache_;         // 最近广播的形状载荷（新目标补发用）
    QSet<Session *> cursorNeedsSync_;      // 接入后还没收到当前光标的新目标

    QTimer            *timer_      = nullptr;
    ScreenCapturer    *capturer_   = nullptr;  // 惰性创建（首次真正需要时）
    int                outputIndex_ = -1;      // -1 = 主屏优先（见 setOutputIndex）
    FrameSource        source_;
    QVector<Session *> targets_;
    int                intervalMs_ = 50;
    quint64            framesSent_ = 0;
    quint64            bytesSent_  = 0;

    StreamCodec                  codec_          = StreamCodec::RawFrames;
    int                          h264Fps_        = 20;
    int                          h264Bitrate_    = 12 * 1000 * 1000;
    int                          h264GopSeconds_ = 2;
    std::unique_ptr<H264Encoder> encoder_;
    bool                         forceKeyframe_  = true;
    bool                         h264Warned_     = false;
    QString                      codecNote_;      // 编码器能力受限说明（见 codecNote()）
    // 预览要 QImage ⇒ 放弃 NV12 快速路径（见 setPreviewImageRequired）
    bool                         previewImageRequired_ = false;
    // 允许用显卡做色彩转换（见 setGpuConversionEnabled）
    bool                         gpuConversionEnabled_ = true;
    // 「抓屏走的是显卡还是 CPU」只报一次。默认 false ⇒ 快速路径可用。
    bool                         capturePathNoted_    = false;
    // 打点行里的 path 标记（NV12 / QImage），只在 profiling_ 下更新
    QString                      perfPath_;

    // 暂停位（隐私遮挡）。**跨 start/stop 保持** —— 用户是在遮挡状态下
    // 停掉监听又再开的，推流不该悄悄恢复（见 HostController::start 里的重锁）。
    bool paused_ = false;

    // 自适应码率状态
    std::function<qint64()> pendingSource_;         // 积压来源（空 = 读真实 targets）
    int  adaptiveBitrate_ = 0;                       // 当前自适应码率（0 = 未开始，用 h264Bitrate_）
    int  adaptiveFps_     = 0;                       // 当前自适应 fps（0 = 未开始，由 intervalMs_ 派生）
    int  baseIntervalMs_  = 50;                      // 基准抓帧间隔（fps 恢复目标）
    bool initialBitrateApplied_ = false;             // 首帧后是否已 setBitrate 真实码率

    // 抓屏失败后的重试状态
    int  retryCooldown_         = 0;    // >0 时本 tick 直接跳过（限频，避免锁屏期间高频重建 D3D）
    int  consecutiveFatalFailures_ = 0; // 连续「非可恢复」失败次数（成功即归零）
    bool captureInterrupted_    = false; // 已发过 captureInterrupted（只在跳变点发，防刷屏）

    // 发送侧背压：每个目标「积压首次超上限」的时刻（毫秒，取自 congestionClock_）。
    // 达标即移出 targets_。键是 Session 指针；已断开的目标在 removeTarget/clearTargets 里清掉。
    QHash<Session *, qint64> congestedSinceMs_;
    // 单调时钟，只用于背压计时（不受系统时间调整影响）。
    QElapsedTimer         congestionClock_;
    // 本 tick 内被判定为「持续超标」的目标，遍历结束后统一移除。
    QVector<Session *>    droppedTargets_;

    // 积压硬上限。超过即跳过本帧。
    //
    // ⚠️ **必须按编码方式分口径**，一个字节数不能同时服务两条路径：
    // · 裸帧：一帧 ≈ 33 MB（4K），上限取 8 MB（小于一帧 ⇒ 慢端逐帧被跳过）。
    // · H.264：同一帧只有几十 KB，8 MB 等于**五秒多的陈旧画面**（12 Mbps 下
    //   约 1.5 MB/s）。上限改为按码率折算的时长，见 pendingLimitBytes()。
    static constexpr qint64 kRawPendingLimitBytes = 8 * 1024 * 1024;
    // H.264 下允许排队的时长（秒）。0.75 s ≈ 15 帧 @20 fps。
    static constexpr double kH264PendingSeconds = 0.75;
    // 派生下限：码率再低也不让上限小到「一帧 IDR 就顶破」。
    static constexpr qint64 kMinPendingLimitBytes = 256 * 1024;

    // 因跳帧而等待新关键帧的目标。跳过的若是 IDR，同样要置位 ——
    // 它没收到就是没收到，与「没收到 P 帧」对参考链的破坏完全一样。
    QSet<Session *> awaitingKeyframe_;
    // 主动请求 IDR 的限频（IDR 是 P 帧的 5–10 倍大，请求太勤会反过来推高积压）。
    QElapsedTimer keyframeClock_;
    qint64        lastKeyframeRequestMs_ = -1;
    int           keyframeRequestCount_  = 0;
    static constexpr qint64 kKeyframeRequestMinMs = 500;

    // 空 = 上次请求已过去够久，可以再要一个 IDR。
    void requestKeyframeThrottled();

    // 持续超标多久后放弃该目标（毫秒，**墙钟**，与抓帧间隔和出帧率无关）。
    static constexpr int kMaxCongestionMs = 5000;

    // ---- 性能打点状态（默认全关，profiling_ 为假时一个计时器都不启动）----
    static constexpr int kProfileSamples = 25;   // 攒多少拍汇总一行（100 ms 拍 ≈ 2.5 s）
    bool                     profiling_ = false;
    std::function<quint64()> injectedCounter_;
    quint64                  lastInjectedRef_ = 0;
    QElapsedTimer            tickClock_;     // 拍间隔
    QElapsedTimer            stageClock_;    // 拍内分段（capture / send 两段共用）
    QElapsedTimer            codecClock_;    // encodeH264 内分段（convert / encode）
    TickProfile              tickProfile_;   // 当前拍已量到的值
    QVector<TickProfile>     profileSamples_;
};

} // namespace lanrdp
