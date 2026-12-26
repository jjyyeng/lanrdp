#pragma once

#include "host/H264Encoder.h"
#include "host/ScreenCapturer.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QRect>
#include <QString>
#include <QVector>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>

class QTimer;

namespace lanrdp {

class ScreenStreamer;

// 画面编码方式
enum class StreamCodec
{
    RawFrames,   // 裸 BGRA（SCREEN_FRAME_RAW）
    H264,        // Media Foundation H.264（SCREEN_FRAME_H264）
};

// 注入式帧源：返回 Ok 表示拿到新帧；未设置时使用内置 DXGI 抓屏。
using FrameSource = std::function<CaptureStatus(QImage *)>;

// ---------------------------------------------------------------------------
// P33：拆两条线程 —— 采集+编码（生产者） / socket+注入（消费者）
//
// 生产者把产出的一帧放进**有界**队列（默认容量 1 帧），消费者取走后扇出给
// 各 Session。队列满时丢最旧的一帧；H.264 参考链被破坏时下一帧强制 IDR。
//
// 约束：4K NV12 一帧 12 MB / BGRA 33 MB —— 队列绝不无界，也不把帧塞进 Qt 的
// 事件队列（那同样是跨线程无界积压）。
// ---------------------------------------------------------------------------

// 生产者 -> 消费者的帧交接单位。
struct StreamPacket
{
    enum class Kind
    {
        RawFrames,
        H264,
    };

    Kind     kind = Kind::RawFrames;
    QImage   image;                   // needImage 路径（预览 / 裸帧）的 QImage；快速路径为空
    QByteArray rawPayload;            // RawFrames：encodeRawFrame() 的结果
    QVector<H264EncodedFrame> units;  // H264：encodeFrame 产出的编码单元（可能为空：流水线延迟）
    int      width  = 0;
    int      height = 0;
    QString  captureNote;             // 非空 = 抓屏路径说明（只在首次产生时带一次）
    quint64  keyframeEpoch = 0;       // 本次编码兑现了消费者的哪一次强制关键帧请求（0 = 无）
    qint64   captureUs = 0;           // 打点：抓屏（含 NV12 直出）
    qint64   convertUs = 0;           // 打点：BGRA -> NV12（needImage H.264 路径）
    qint64   encodeUs  = 0;           // 打点：编码 / 裸帧序列化
    qint64   periodUs  = 0;           // 打点：距上一拍的间隔
    QString  perfPath;                // 打点：QImage / NV12
    // 隐私遮挡（v11）：这一帧是暂停前特意合成的纯黑 IDR，不是抓屏出来的；
    // 消费者在 paused 状态下也要放行它（恰好一帧），之后不再收帧。
    bool     curtain = false;
};

// 有界帧队列：容量固定（默认 1 帧），满时丢最旧再放新帧。
// 跨线程：生产者 push、消费者 pop。
class StreamFrameQueue
{
public:
    explicit StreamFrameQueue(int capacity = 1);

    // 放入一帧；若因此丢掉了最旧帧返回 true（调用方据此处理参考链）。
    bool    push(StreamPacket &&packet);
    // 取出最旧一帧；空返回 false。
    bool    pop(StreamPacket *out);
    void    clear();
    int     capacity() const;
    int     size() const;
    quint64 droppedCount() const;

private:
    mutable QMutex           mutex_;
    std::deque<StreamPacket> frames_;
    int                      capacity_ = 1;
    quint64                  dropped_  = 0;
};

// 生产者 -> 消费者的共享报告。
// mirrors 是生产侧状态的最新镜像（消费侧覆盖自己的只读状态）；
// 边沿事件由生产者置位、消费侧 takeReport() 后清零。
struct ProducerReport
{
    // ---- 状态镜像 ----
    bool           h264Active              = false;
    QString        encoderName;
    bool           bitrateControlAvailable = false;
    QString        codecNote;
    int            adaptiveBitrate = 0;   // 0 = 未开始（用用户设的码率）
    QString        sourceInfo;
    QRect          capturedRect;
    bool           cursorAvailable = false;   // 内置抓屏器存在（cursor.valid 可能仍为 false）
    CursorSnapshot cursor;
    bool           coolingDown = false;
    quint64        queueDropped = 0;

    // ---- 边沿事件 ----
    bool    captureInterrupted = false;
    QString interruptedReason;
    bool    captureResumed = false;
    bool    failedStop = false;
    QString failedError;
    bool    codecFallback = false;
    QString fallbackReason;
    QString encoderNote;           // 非空 = 新产生的一次性编码器说明
    bool    cursorReset = false;   // 抓屏器作废 ⇒ 消费侧隐藏指针并清跟踪
    bool    outputIndexCorrected = false;
    int     correctedOutputIndex = -1;
    bool    curtainPrepared = false;   // 隐私遮挡：黑帧（若有）已入队 / 生产者已停拍
};

// 采集 + 编码线程（独立 QThread 内的 worker）。
//
// 拥有 ScreenCapturer（含 Nv12Converter）、H264Encoder、抓屏/编码节拍、
// 失败限频重试与降级；产出写入 StreamFrameQueue（容量 1），并通知消费侧。
// 所有命令从消费线程投递（QueuedConnection）到本对象线程执行。
class StreamProducer : public QObject
{
    Q_OBJECT

public:
    struct Config
    {
        int          intervalMs           = 50;
        StreamCodec  codec                = StreamCodec::RawFrames;
        int          h264Fps              = 20;
        int          h264Bitrate          = 12 * 1000 * 1000;
        int          h264GopSeconds       = 2;
        int          outputIndex          = -1;
        bool         previewImageRequired = false;
        bool         gpuConversionEnabled = true;
        bool         paused               = false;
        bool         profiling            = false;
        quint64      keyframeEpoch        = 0;
        FrameSource  source;
    };

    explicit StreamProducer(ScreenStreamer *consumer, QObject *parent = nullptr);
    ~StreamProducer() override;

    // ---- 消费线程调用的线程安全入口（内部投递到生产者线程）----
    void configure(const Config &config);
    void setSource(FrameSource source);
    void setOutputIndex(int index);
    void setCodec(StreamCodec codec);
    void setH264Params(int fps, int bitrateBps, int gopSeconds);
    void setIntervalMs(int ms);
    void setPaused(bool paused);
    // 隐私遮挡（v11）：进入时用最后一次编码宽高合成一帧纯黑 NV12（Y=16 / UV=128）
    // 编成 IDR 塞进队列，然后停拍（paused_ = true）；退出时恢复并 dropEncoder()
    // ⇒ 恢复首帧是 IDR。没有已打开的编码器（还没编过帧）时只停拍、不合成黑帧。
    void enterCurtain();
    void leaveCurtain();
    void setPreviewImageRequired(bool on);
    void setGpuConversionEnabled(bool on);
    void setTargetsPresent(bool present);
    void setProfilingEnabled(bool on);
    void requestKeyframe(quint64 epoch);
    void applyAdaptiveBitrate(int bitrateBps);
    void start();
    void stop();
    void discardPendingFrames();

    // ---- 线程安全读口 ----
    ProducerReport takeReport();
    bool           takePacket(StreamPacket *out);
    void           clearNotifyPending();
    quint64        droppedFrameCount() const;

    // 只允许在生产者线程执行（析构时 BlockingQueued 投递）。
    void shutdown();

private slots:
    void onTick();

private:
    void applyConfig(const Config &config);
    void ensureTimer();
    void startWorker();
    void stopWorker();

    void publish(bool notify);
    void notifyConsumer();
    void markReport(const std::function<void(ProducerReport &)> &fn);

    CaptureStatus captureFrame(QImage *out, QString *error);
    CaptureStatus captureFrameNv12(QByteArray *out, int *width, int *height, QString *error);
    bool          ensureCapturer(CaptureStatus *status, QString *error);
    CaptureStatus dropCapturerAndReport(CaptureStatus status, const QString &captureError,
                                        QString *error);
    void          dropCapturer();
    void          dropEncoder();
    void          handleCaptureFailure(CaptureStatus status, const QString &error);

    bool encodeH264Nv12(const QByteArray &nv12, int width, int height,
                        QVector<H264EncodedFrame> *out, QString *error);
    bool encodeH264(const QImage &frame, QVector<H264EncodedFrame> *out, QString *error);

    ScreenStreamer *consumer_ = nullptr;

    QTimer            *timer_      = nullptr;   // 在生产者线程里创建
    ScreenCapturer    *capturer_   = nullptr;  // 惰性创建（仅生产者线程访问）
    int                outputIndex_ = -1;
    FrameSource        source_;
    int                intervalMs_ = 50;

    StreamCodec                  codec_             = StreamCodec::RawFrames;
    int                          h264Fps_           = 20;
    int                          h264Bitrate_       = 12 * 1000 * 1000;
    int                          h264GopSeconds_    = 2;
    std::unique_ptr<H264Encoder> encoder_;
    bool                         forceKeyframe_     = true;
    bool                         lastEncodeForced_  = false;
    QString                      codecNote_;
    bool                         previewImageRequired_ = false;
    bool                         gpuConversionEnabled_ = true;
    bool                         capturePathNoted_    = false;

    bool    paused_         = false;
    bool    running_        = false;
    bool    targetsPresent_ = false;

    int  adaptiveBitrate_        = 0;
    bool initialBitrateApplied_  = true;

    int  retryCooldown_            = 0;
    int  consecutiveFatalFailures_ = 0;
    bool captureInterrupted_       = false;

    // 强制关键帧请求的跨线程回执：消费者每要一次就递增 epoch；
    // 生产侧编码时用掉它并把 epoch 放在产出帧上，消费侧据此清除“待兑现”位。
    quint64 pendingKeyframeEpoch_ = 0;

    // 性能打点（只有 profiling_ 为真时计时）
    bool          profiling_   = false;
    qint64        convertUs_   = 0;
    qint64        encodeUs_    = 0;
    QElapsedTimer stageClock_;
    QElapsedTimer codecClock_;
    QElapsedTimer tickClock_;

    StreamFrameQueue    queue_;
    mutable QMutex      reportMutex_;
    ProducerReport      report_;
    std::atomic<bool>   notifyPending_{false};
};

} // namespace lanrdp
