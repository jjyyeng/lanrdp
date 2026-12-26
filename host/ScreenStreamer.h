#pragma once

#include "host/StreamProducer.h"   // StreamCodec / FrameSource 与生产者协作接口

#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QRect>
#include <QString>
#include <QVector>

#include <QHash>
#include <QSet>

#include <functional>

class QThread;

namespace lanrdp {

class Session;

// 抓屏 -> 编码 -> 扇出到多条 Session 的推送器（消费者 / 门面）。
//
// P33 起分两条线程：
// · 采集 + 编码在 StreamProducer 的独立线程（ScreenCapturer / H264Encoder 归它）；
//   产出经有界帧队列（容量 1 帧，丢旧 + 强制 IDR）交给本对象。
// · 本对象留在宿主线程（socket / 输入注入线程）：逐目标背压 / 断连 / 自适应码率 /
//   光标广播 / 扇出 / 性能汇总都在这里，公开 API 与信号保持不变。
class ScreenStreamer : public QObject
{
    Q_OBJECT

public:
    // 帧源：返回 Ok 表示拿到新帧；未设置时使用内置 DXGI 抓屏。
    using FrameSource = std::function<CaptureStatus(QImage *)>;

    explicit ScreenStreamer(QObject *parent = nullptr);
    ~ScreenStreamer() override;

    static CaptureStatus captureStatusForInitFailure(bool recoverable);

    void setIntervalMs(int ms);
    int  intervalMs() const { return intervalMs_; }

    void setSource(FrameSource source);

    // 自适应码率：注入式「发送队列积压」来源（默认空 = 读真实 targets 的 pendingBytes）。
    void setPendingSource(std::function<qint64()> source);
    // 单目标积压注入（测试用）：优先于 setPendingSource；传空 function 清除。
    void setPendingSourceFor(Session *session, std::function<qint64()> source);

    // 编码方式。切到 H264 后编码器在首帧时惰性创建（在采集线程里）。
    void        setCodec(StreamCodec codec);
    StreamCodec codec() const { return codec_; }

    // H.264 参数（码率单位 bit/s；gopSeconds<=0 表示用编码器默认值）
    void setH264Params(int fps, int bitrateBps, int gopSeconds);

    // 当前自适应后的码率（首帧后 = 用户设的码率；之后随积压升降）。
    int adaptiveBitrate() const;

    // 实际正在使用的编码器名；未启用 H.264 或初始化失败时为空串。
    QString codecInfo() const { return encoderName_; }

    // 编码器能力受限说明（见旧注释）。空串 = 没有。
    QString codecNote() const { return codecNote_; }

    // 是否真的在用 H.264 编码（开启后编码器创建成功才为 true）
    bool h264Active() const { return encoderActive_; }

    // **实际**在用的编码。H.264 一旦编码失败就永久降级为裸帧。
    StreamCodec effectiveCodec() const
    {
        return encoderActive_ ? StreamCodec::H264 : StreamCodec::RawFrames;
    }

    void addTarget(Session *session);
    void removeTarget(Session *session);
    void clearTargets();
    int  targetCount() const { return targets_.size(); }

    // 多屏：换屏 = 重建抓屏器 + 强制关键帧；传 -1 = 回到「主屏优先」。
    void setOutputIndex(int index);
    int  outputIndex() const { return outputIndex_; }

    // 让下一帧成为关键帧（只对 H.264 有意义）。
    void requestKeyframe();

    // 是否还有「待兑现的强制关键帧」请求（诊断 / 测试用）。
    bool keyframeRequested() const { return forceKeyframe_; }

    // 该目标是否正「等一个新的关键帧」（诊断 / 测试用）。
    bool targetAwaitsKeyframe(Session *session) const
    {
        return awaitingKeyframe_.contains(session);
    }

    // 当前生效的积压上限（按实际编码方式与码率派生）。
    qint64 pendingLimitBytes() const;

    int keyframeRequestCount() const { return keyframeRequestCount_; }

    void start();
    void stop();
    bool isRunning() const { return running_; }

    // 暂停推流（隐私遮挡用）：恢复时强制重建编码器（下一帧 IDR）。
    void setPaused(bool paused);
    bool isPaused() const { return paused_; }

    // 协议 v11 隐私遮挡：进入时隐藏远端光标、让生产者用最后一次编码宽高合成
    // 一帧纯黑 IDR 并放行（遮蔽旧画面），随后停流；退出时恢复并强制首帧 IDR。
    void setCurtain(bool on);
    bool isCurtained() const { return curtained_; }

    quint64 framesSent() const { return framesSent_; }
    quint64 bytesSent() const { return bytesSent_; }
    void    resetStats();

    // 性能打点（默认关，环境变量 LANRDP_PERF=1）。
    void setProfilingEnabled(bool on);
    bool profilingEnabled() const { return profiling_; }

    // 「本机预览要一张 QImage」= 抓屏走 QImage 路径。
    void setPreviewImageRequired(bool on);
    bool previewImageRequired() const { return previewImageRequired_; }

    // 设置里的「使用显卡做色彩转换」。
    void setGpuConversionEnabled(bool on);
    bool gpuConversionEnabled() const { return gpuConversionEnabled_; }

    // 注入计数器来源（打点用）：返回累计注入事件数。
    void setInjectedCounter(std::function<quint64()> counter);

    // 抓屏源描述（内置 DXGI 抓屏初始化成功后才有效）
    QString sourceInfo() const { return sourceInfo_; }

    // ---- 远端光标（协议 v8）----
    using CursorSource = std::function<bool(CursorSnapshot *)>;
    void setCursorSource(CursorSource source);

    // 被抓显示器在屏幕坐标系中的矩形；尚未抓到首帧时返回空矩形。
    QRect capturedRect() const { return capturedRect_; }

    // 有界帧队列累计丢掉的旧帧数（诊断 / 测试用）。
    quint64 queueDroppedCount() const { return queueDropped_; }

signals:
    void frameCaptured(const QImage &frame);
    void frameSizeChanged(QSize size);
    void captureNote(const QString &note);
    void failed(const QString &error);
    void codecFallback(const QString &reason);
    void encoderNote(const QString &note);
    void targetCongested(lanrdp::Session *session, const QString &reason);
    void captureInterrupted(const QString &reason);
    void captureResumed();
    void perfSample(const QString &line);

private:
    friend class StreamProducer;

    // 生产者线程的产出通知（QueuedConnection，经生产者合并后投递）。
    void onProducerReady();

    void ensureProducer();
    void teardownProducer();

    // 记一次「要强制关键帧」并通知生产者线程。
    void requestKeyframeForced();
    void clearEncoderMirror();

    // 应用生产者报告（镜像 + 边沿事件），发对应信号。
    void applyReport(const ProducerReport &report);

    // 把一帧扇出到各目标并处理性能打点。
    void deliverPacket(StreamPacket &packet);

    // 每 tick 的积压自适应（调码率 / 间隔）
    void applyAdaptiveStep();
    void applyIntervalMs(int ms);

    // 某目标当前的发送积压（单目标注入 → 全局注入 → 真实 socket）。
    qint64 pendingBytesFor(Session *session) const;

    bool targetAcceptsFrame(Session *session);
    void checkCongestion();
    void dropCongestedTargets();

    // 把编码出的若干单元扇出给所有目标
    void sendH264Units(const QVector<H264EncodedFrame> &units, int width, int height);
    void sendRawPayload(const QByteArray &payload);

    // 一拍的分段耗时（微秒）。
    struct TickProfile
    {
        qint64 captureUs = 0;
        qint64 convertUs = 0;
        qint64 encodeUs  = 0;
        qint64 sendUs    = 0;
        qint64 periodUs  = 0;
        qint64 injected  = 0;

        qint64 totalUs() const { return captureUs + convertUs + encodeUs + sendUs; }
    };

    void profileTickSnapshot();

    // ---- 远端光标（协议 v8）----
    void pollCursor(const CursorSnapshot *builtin);
    void applyCursorSnapshot(const CursorSnapshot &snap);
    void syncCursorToNewTargets();
    void resetCursorState(bool hideRemote);

    std::function<bool(CursorSnapshot *)> cursorSource_;
    bool        cursorPosKnown_ = false;
    bool        cursorVisible_  = false;
    quint16     cursorNx_       = 0;
    quint16     cursorNy_       = 0;
    quint32     cursorShapeRev_ = 0;
    QByteArray  cursorShapeCache_;
    QSet<Session *> cursorNeedsSync_;

    QThread       *producerThread_ = nullptr;
    StreamProducer *producer_      = nullptr;

    FrameSource        source_;

    QVector<Session *> targets_;
    int                intervalMs_ = 50;
    quint64            framesSent_ = 0;
    quint64            bytesSent_  = 0;

    StreamCodec codec_                 = StreamCodec::RawFrames;
    int         h264Fps_               = 20;
    int         h264Bitrate_           = 12 * 1000 * 1000;
    int         h264GopSeconds_        = 2;
    bool        forceKeyframe_         = true;
    bool        h264Warned_            = false;
    QString     codecNote_;
    bool        previewImageRequired_  = false;
    bool        gpuConversionEnabled_  = true;
    QString     perfPath_;

    // 生产者状态的只读镜像（由 applyReport 更新；getter 在宿主线程同步可读）
    bool    encoderActive_          = false;
    QString encoderName_;
    bool    bitrateControlAvailable_ = false;
    QString sourceInfo_;
    QRect   capturedRect_;
    int     outputIndex_            = -1;
    quint64 queueDropped_           = 0;

    bool paused_  = false;
    bool running_ = false;
    // v11 隐私遮挡：curtained_ = 正在遮挡；waitingCurtainFrame_ = 还在等生产者
    // 合成的那一帧黑 IDR（暂停状态下只放行带 curtain 标记的帧）。
    bool curtained_            = false;
    bool waitingCurtainFrame_  = false;

    // 强制关键帧回执：每次请求递增 epoch，生产侧在兑现的那帧上回报。
    quint64 keyframeRequestEpoch_ = 0;

    // 自适应码率状态
    std::function<qint64()> pendingSource_;
    QHash<Session *, std::function<qint64()>> pendingSourceBySession_;
    int  adaptiveBitrate_       = 0;
    int  adaptiveFps_           = 0;
    int  baseIntervalMs_        = 50;

    // 发送侧背压
    QHash<Session *, qint64> congestedSinceMs_;
    QElapsedTimer            congestionClock_;
    QVector<Session *>       droppedTargets_;

    static constexpr qint64 kRawPendingLimitBytes = 8 * 1024 * 1024;
    static constexpr double kH264PendingSeconds   = 0.75;
    static constexpr qint64 kMinPendingLimitBytes = 256 * 1024;

    QSet<Session *> awaitingKeyframe_;
    QElapsedTimer   keyframeClock_;
    qint64          lastKeyframeRequestMs_ = -1;
    int             keyframeRequestCount_  = 0;
    static constexpr qint64 kKeyframeRequestMinMs = 500;

    void requestKeyframeThrottled();

    static constexpr int kMaxCongestionMs = 5000;

    // ---- 性能打点状态 ----
    static constexpr int kProfileSamples = 25;
    bool                     profiling_ = false;
    std::function<quint64()> injectedCounter_;
    quint64                  lastInjectedRef_ = 0;
    QElapsedTimer            stageClock_;   // 扇出分段
    TickProfile              tickProfile_;
    QVector<TickProfile>     profileSamples_;
};

} // namespace lanrdp
