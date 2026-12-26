#include "host/StreamProducer.h"

#include "host/ScreenStreamer.h"

#include "common/ColorConvert.h"
#include "common/MfRuntime.h"
#include "host/Nv12Converter.h"
#include "protocol/ScreenFrame.h"

#include <QElapsedTimer>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <cstring>
#include <utility>

namespace lanrdp {

namespace {

// 一次抓帧失败后跳过多少个 tick 再试。
// 不加闸门的话，锁屏期间会按帧率频率重建 D3D 设备（枚举适配器 + CreateDevice 代价不低）。
constexpr int kRetryCooldownTicks = 10;

// 「非可恢复」失败连续多少次才放弃。可恢复失效（ACCESS_LOST 一类）**不看这个数**——
// 那类中断天生会自愈，而它的典型时长（锁屏）可能达数分钟。
constexpr int kMaxConsecutiveFatalFailures = 3;

// 等新帧的上限（见 ScreenStreamer 里的原注释 / test_hostcontroller 的量化）。
// 现在抓屏在独立线程里跑，这个等待也就不再挤占 socket / 注入线程。
constexpr int kMaxAcquireWaitMs = 15;

bool anyKeyframe(const QVector<H264EncodedFrame> &units)
{
    for (const H264EncodedFrame &unit : units) {
        if (unit.keyframe)
            return true;
    }
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// StreamFrameQueue
// ---------------------------------------------------------------------------

StreamFrameQueue::StreamFrameQueue(int capacity)
    : capacity_(qMax(1, capacity))
{
}

bool StreamFrameQueue::push(StreamPacket &&packet)
{
    QMutexLocker lock(&mutex_);
    bool droppedOld = false;
    while (static_cast<int>(frames_.size()) >= capacity_) {
        frames_.pop_front();
        ++dropped_;
        droppedOld = true;
    }
    frames_.push_back(std::move(packet));
    return droppedOld;
}

bool StreamFrameQueue::pop(StreamPacket *out)
{
    QMutexLocker lock(&mutex_);
    if (frames_.empty())
        return false;
    if (out)
        *out = std::move(frames_.front());
    frames_.pop_front();
    return true;
}

void StreamFrameQueue::clear()
{
    QMutexLocker lock(&mutex_);
    frames_.clear();
}

int StreamFrameQueue::capacity() const
{
    return capacity_;
}

int StreamFrameQueue::size() const
{
    QMutexLocker lock(&mutex_);
    return static_cast<int>(frames_.size());
}

quint64 StreamFrameQueue::droppedCount() const
{
    QMutexLocker lock(&mutex_);
    return dropped_;
}

// ---------------------------------------------------------------------------
// StreamProducer
// ---------------------------------------------------------------------------

StreamProducer::StreamProducer(ScreenStreamer *consumer, QObject *parent)
    : QObject(parent)
    , consumer_(consumer)
    , queue_(1)
{
}

StreamProducer::~StreamProducer()
{
    // 正常路径下析构前已由消费者调用 shutdown()（在生产者线程里收尾）。
    // 这里只兜底清理（已经跨线程不可再碰 COM 对象，故仅在仍残留时释放指针）。
    delete capturer_;
    capturer_ = nullptr;
    encoder_.reset();
}

void StreamProducer::applyConfig(const Config &cfg)
{
    intervalMs_            = qMax(1, cfg.intervalMs);
    codec_                 = cfg.codec;
    h264Fps_               = qMax(1, cfg.h264Fps);
    h264Bitrate_           = qMax(100000, cfg.h264Bitrate);
    h264GopSeconds_        = cfg.h264GopSeconds;
    outputIndex_           = cfg.outputIndex;
    previewImageRequired_  = cfg.previewImageRequired;
    gpuConversionEnabled_  = cfg.gpuConversionEnabled;
    paused_                = cfg.paused;
    profiling_             = cfg.profiling;
    source_                = cfg.source;
    // 新配置 = 新编码器：等首个有效帧时惰性打开。
    forceKeyframe_         = true;
    initialBitrateApplied_ = false;
    adaptiveBitrate_       = 0;
    if (cfg.keyframeEpoch > pendingKeyframeEpoch_)
        pendingKeyframeEpoch_ = cfg.keyframeEpoch;
}

void StreamProducer::configure(const Config &config)
{
    QMetaObject::invokeMethod(
        this, [this, config]() { applyConfig(config); }, Qt::QueuedConnection);
}

void StreamProducer::setSource(FrameSource source)
{
    QMetaObject::invokeMethod(
        this, [this, source = std::move(source)]() mutable { source_ = std::move(source); },
        Qt::QueuedConnection);
}

void StreamProducer::setOutputIndex(int index)
{
    QMetaObject::invokeMethod(
        this,
        [this, index]() {
            if (outputIndex_ == index)
                return;
            outputIndex_ = index;
            dropCapturer();
            forceKeyframe_            = true;
            retryCooldown_            = 0;
            consecutiveFatalFailures_ = 0;
        },
        Qt::QueuedConnection);
}

void StreamProducer::setCodec(StreamCodec codec)
{
    QMetaObject::invokeMethod(
        this,
        [this, codec]() {
            if (codec_ == codec)
                return;
            codec_ = codec;
            dropEncoder();
            codecNote_.clear();
        },
        Qt::QueuedConnection);
}

void StreamProducer::setH264Params(int fps, int bitrateBps, int gopSeconds)
{
    QMetaObject::invokeMethod(
        this,
        [this, fps, bitrateBps, gopSeconds]() {
            h264Fps_        = qMax(1, fps);
            h264Bitrate_    = qMax(100000, bitrateBps);
            h264GopSeconds_ = gopSeconds;
            dropEncoder();
        },
        Qt::QueuedConnection);
}

void StreamProducer::setIntervalMs(int ms)
{
    QMetaObject::invokeMethod(
        this,
        [this, ms]() {
            intervalMs_ = qMax(1, ms);
            if (timer_ && timer_->isActive())
                timer_->start(intervalMs_);
        },
        Qt::QueuedConnection);
}

void StreamProducer::setPaused(bool paused)
{
    QMetaObject::invokeMethod(
        this,
        [this, paused]() {
            if (paused_ == paused)
                return;
            paused_ = paused;
            if (paused_) {
                queue_.clear();
            } else {
                // 恢复时强制重建编码器（⇒ 下一帧是 IDR）：遮挡解除的那一刻
                // 正是机主最希望对方立刻看清的时刻（与旧实现一致）。
                dropEncoder();
            }
        },
        Qt::QueuedConnection);
}

void StreamProducer::enterCurtain()
{
    QMetaObject::invokeMethod(
        this,
        [this]() {
            // 丢掉暂停前还没被消费的余帧：遮挡一旦开启，一帧真实画面也不能漏出去。
            queue_.clear();

            const int w = encoder_ ? encoder_->width() : 0;
            const int h = encoder_ ? encoder_->height() : 0;
            if (w > 0 && h > 0 && (w % 2) == 0 && (h % 2) == 0) {
                const int      ySize = w * h;
                QByteArray     nv12(ySize * 3 / 2, static_cast<char>(0x80));   // UV = 128
                std::memset(nv12.data(), 16, static_cast<std::size_t>(ySize));   // Y = 16

                // 先 drop 再编：新开的编码器首帧必为 IDR，不依赖编码器是否提供
                // ICodecAPI 强制关键帧能力（控制端解码器正等着一个 IDR 才能换掉旧画面）。
                dropEncoder();
                QVector<H264EncodedFrame> encoded;
                QString                   err;
                const bool ok = encodeH264Nv12(nv12, w, h, &encoded, &err);
                if (ok && encoder_) {
                    // 同步 MFT 可能有一帧流水线延迟：DRAIN 把黑帧取出来。
                    // 遮挡结束后编码器本来就要重建，这里 drain 无副作用。
                    QVector<H264EncodedFrame> tail;
                    encoder_->flush(tail);
                    encoded += tail;
                }
                if (ok && !encoded.isEmpty()) {
                    StreamPacket packet;
                    packet.kind    = StreamPacket::Kind::H264;
                    packet.units   = std::move(encoded);
                    packet.width   = w;
                    packet.height  = h;
                    packet.curtain = true;
                    queue_.push(std::move(packet));
                }
            }

            paused_ = true;   // 之后 onTick 一拍都不抓；黑帧已在队列里等消费侧放行
            markReport([](ProducerReport &r) { r.curtainPrepared = true; });
            publish(true);
        },
        Qt::QueuedConnection);
}

void StreamProducer::leaveCurtain()
{
    QMetaObject::invokeMethod(
        this,
        [this]() {
            paused_ = false;
            // 与 setPaused(false) 同一口径：重建编码器 ⇒ 恢复首帧是 IDR。
            dropEncoder();
        },
        Qt::QueuedConnection);
}

void StreamProducer::setPreviewImageRequired(bool on)
{
    QMetaObject::invokeMethod(
        this, [this, on]() { previewImageRequired_ = on; }, Qt::QueuedConnection);
}

void StreamProducer::setGpuConversionEnabled(bool on)
{
    QMetaObject::invokeMethod(
        this,
        [this, on]() {
            if (gpuConversionEnabled_ == on)
                return;
            gpuConversionEnabled_ = on;
            if (capturer_)
                capturer_->setGpuConversionEnabled(on);
            capturePathNoted_ = false;
        },
        Qt::QueuedConnection);
}

void StreamProducer::setTargetsPresent(bool present)
{
    QMetaObject::invokeMethod(
        this,
        [this, present]() {
            targetsPresent_ = present;
            if (!present)
                queue_.clear();
        },
        Qt::QueuedConnection);
}

void StreamProducer::setProfilingEnabled(bool on)
{
    QMetaObject::invokeMethod(
        this,
        [this, on]() {
            if (profiling_ == on)
                return;
            profiling_ = on;
            if (on)
                tickClock_.invalidate();
        },
        Qt::QueuedConnection);
}

void StreamProducer::requestKeyframe(quint64 epoch)
{
    QMetaObject::invokeMethod(
        this,
        [this, epoch]() {
            if (epoch > 0)
                pendingKeyframeEpoch_ = epoch;
            forceKeyframe_ = true;
        },
        Qt::QueuedConnection);
}

void StreamProducer::applyAdaptiveBitrate(int bitrateBps)
{
    QMetaObject::invokeMethod(
        this,
        [this, bitrateBps]() {
            // 只有编码器**真的接受**了新码率才更新跟踪值。
            if (encoder_ && encoder_->setBitrate(bitrateBps))
                adaptiveBitrate_ = bitrateBps;
        },
        Qt::QueuedConnection);
}

void StreamProducer::start()
{
    QMetaObject::invokeMethod(this, [this]() { startWorker(); }, Qt::QueuedConnection);
}

void StreamProducer::stop()
{
    QMetaObject::invokeMethod(this, [this]() { stopWorker(); }, Qt::QueuedConnection);
}

void StreamProducer::discardPendingFrames()
{
    queue_.clear();
}

ProducerReport StreamProducer::takeReport()
{
    QMutexLocker   lock(&reportMutex_);
    ProducerReport out = report_;
    report_.captureInterrupted    = false;
    report_.interruptedReason.clear();
    report_.captureResumed        = false;
    report_.failedStop            = false;
    report_.failedError.clear();
    report_.codecFallback         = false;
    report_.fallbackReason.clear();
    report_.encoderNote.clear();
    report_.cursorReset           = false;
    report_.outputIndexCorrected  = false;
    report_.correctedOutputIndex  = -1;
    report_.curtainPrepared       = false;
    return out;
}

bool StreamProducer::takePacket(StreamPacket *out)
{
    return queue_.pop(out);
}

void StreamProducer::clearNotifyPending()
{
    notifyPending_.store(false);
}

quint64 StreamProducer::droppedFrameCount() const
{
    return queue_.droppedCount();
}

void StreamProducer::shutdown()
{
    stopWorker();
    if (timer_) {
        timer_->stop();
        delete timer_;
        timer_ = nullptr;
    }
    if (encoder_) {
        encoder_->close();
        encoder_.reset();
    }
    delete capturer_;
    capturer_ = nullptr;
    queue_.clear();
    releaseMfRuntime();
}

void StreamProducer::ensureTimer()
{
    if (timer_)
        return;
    timer_ = new QTimer(this);
    timer_->setTimerType(Qt::PreciseTimer);
    connect(timer_, &QTimer::timeout, this, &StreamProducer::onTick);
}

void StreamProducer::startWorker()
{
    ensureTimer();
    retryCooldown_ = 0;
    running_       = true;
    if (!timer_->isActive())
        timer_->start(intervalMs_);
}

void StreamProducer::stopWorker()
{
    running_ = false;
    if (timer_)
        timer_->stop();
    queue_.clear();
}

void StreamProducer::markReport(const std::function<void(ProducerReport &)> &fn)
{
    QMutexLocker lock(&reportMutex_);
    fn(report_);
}

void StreamProducer::publish(bool notify)
{
    const bool    cursorAvailable = (capturer_ != nullptr);
    CursorSnapshot snap;
    if (capturer_)
        snap = capturer_->cursorSnapshot();
    const QString sourceInfo   = capturer_ ? capturer_->deviceInfo() : QString();
    const QRect   capturedRect = (capturer_ && capturer_->isReady()) ? capturer_->monitorRect()
                                                                      : QRect();
    const bool    h264Active   = (encoder_ != nullptr);
    const QString encoderName  = encoder_ ? encoder_->encoderName() : QString();
    const bool    bitrateCtrl  = encoder_ && encoder_->bitrateControlAvailable();
    const quint64 dropped      = queue_.droppedCount();
    {
        QMutexLocker lock(&reportMutex_);
        report_.h264Active              = h264Active;
        report_.encoderName             = encoderName;
        report_.bitrateControlAvailable = bitrateCtrl;
        report_.codecNote               = codecNote_;
        report_.adaptiveBitrate         = adaptiveBitrate_;
        report_.sourceInfo              = sourceInfo;
        report_.capturedRect            = capturedRect;
        report_.cursorAvailable         = cursorAvailable;
        if (cursorAvailable)
            report_.cursor = snap;
        report_.coolingDown = retryCooldown_ > 0;
        report_.queueDropped = dropped;
    }
    if (notify)
        notifyConsumer();
}

void StreamProducer::notifyConsumer()
{
    if (!consumer_)
        return;
    if (notifyPending_.exchange(true))
        return;   // 消费侧还没处理上一轮：合并通知（状态在 report_ 里是最新的）
    ScreenStreamer *c = consumer_;
    QMetaObject::invokeMethod(
        c, [c]() { c->onProducerReady(); }, Qt::QueuedConnection);
}

bool StreamProducer::ensureCapturer(CaptureStatus *status, QString *error)
{
    if (capturer_)
        return true;

    capturer_ = new ScreenCapturer();
    QString initError;
    bool    recoverable = false;
    if (!capturer_->init(&initError, &recoverable, outputIndex_)) {
        delete capturer_;
        capturer_ = nullptr;
        if (error)
            *error = initError;
        if (status) {
            *status = (recoverable ? CaptureStatus::RecoverableLost : CaptureStatus::Failed);
        }
        return false;
    }

    // 请求的那块屏不在了 ⇒ ScreenCapturer 已回落主屏。记下真实 index 并回报校正。
    const int actual = capturer_->outputIndex();
    if (actual != outputIndex_) {
        outputIndex_ = actual;
        markReport([actual](ProducerReport &r) {
            r.outputIndexCorrected = true;
            r.correctedOutputIndex = actual;
        });
    }
    capturer_->setGpuConversionEnabled(gpuConversionEnabled_);
    capturePathNoted_ = false;
    return true;
}

void StreamProducer::dropCapturer()
{
    if (capturer_) {
        delete capturer_;
        capturer_ = nullptr;
    }
    capturePathNoted_ = false;
}

CaptureStatus StreamProducer::dropCapturerAndReport(CaptureStatus status,
                                                    const QString &captureError, QString *error)
{
    // 失败的抓屏器一律作废，下次抓帧走惰性初始化重建（与旧实现同一条自愈路径）。
    delete capturer_;
    capturer_         = nullptr;
    capturePathNoted_ = false;

    // 抓屏器作废 = 光标状态也作废；让消费侧收起旧指针并清空已广播跟踪。
    markReport([](ProducerReport &r) {
        r.cursorReset    = true;
        r.cursorAvailable = false;
    });

    if (error)
        *error = captureError;
    return status;
}

CaptureStatus StreamProducer::captureFrame(QImage *out, QString *error)
{
    if (error)
        error->clear();

    // 1) 注入的帧源优先（测试 / 自定义源）
    if (source_)
        return source_(out);

    // 2) 内置 DXGI 抓屏，惰性初始化
    CaptureStatus initStatus = CaptureStatus::Failed;
    if (!ensureCapturer(&initStatus, error))
        return initStatus;

    QString            captureError;
    const CaptureStatus status =
        capturer_->capture(out, qMin(intervalMs_, kMaxAcquireWaitMs), &captureError);

    if (status == CaptureStatus::Ok || status == CaptureStatus::NoNewFrame)
        return status;
    return dropCapturerAndReport(status, captureError, error);
}

CaptureStatus StreamProducer::captureFrameNv12(QByteArray *out, int *width, int *height,
                                               QString *error)
{
    if (error)
        error->clear();
    if (!out || !width || !height)
        return CaptureStatus::Failed;

    // 1) 注入的帧源（测试 / 自定义源）：它只能给出 QImage，按老路转一次。
    if (source_) {
        QImage frame;
        const CaptureStatus status = source_(&frame);
        if (status != CaptureStatus::Ok)
            return status;
        if (frame.isNull())
            return CaptureStatus::Failed;

        const QImage source = (frame.format() == QImage::Format_ARGB32)
                                  ? frame
                                  : frame.convertToFormat(QImage::Format_ARGB32);
        QByteArray nv12;
        if (source.isNull()
            || !Nv12Converter::convertCpu(source.constBits(),
                                          static_cast<int>(source.bytesPerLine()),
                                          source.width(), source.height(), &nv12)) {
            if (error)
                *error = QStringLiteral("BGRA -> NV12 转换失败");
            return CaptureStatus::Failed;
        }
        *width  = source.width();
        *height = source.height();
        *out    = std::move(nv12);
        return CaptureStatus::Ok;
    }

    // 2) 内置 DXGI 抓屏
    CaptureStatus initStatus = CaptureStatus::Failed;
    if (!ensureCapturer(&initStatus, error))
        return initStatus;

    QString            captureError;
    const CaptureStatus status =
        capturer_->captureNv12(out, qMin(intervalMs_, kMaxAcquireWaitMs), &captureError);

    if (status == CaptureStatus::Ok) {
        *width  = capturer_->width();
        *height = capturer_->height();
        return status;
    }
    if (status == CaptureStatus::NoNewFrame)
        return status;
    return dropCapturerAndReport(status, captureError, error);
}

void StreamProducer::dropEncoder()
{
    if (encoder_) {
        encoder_->close();
        encoder_.reset();
    }
    forceKeyframe_         = true;
    initialBitrateApplied_ = false;
    adaptiveBitrate_       = 0;   // 新编码器，自适应码率回到用户值
}

bool StreamProducer::encodeH264Nv12(const QByteArray &nv12, int width, int height,
                                    QVector<H264EncodedFrame> *out, QString *error)
{
    if (error)
        error->clear();
    if (nv12.isEmpty() || width <= 0 || height <= 0)
        return false;
    if ((width % 2) != 0 || (height % 2) != 0) {
        if (error) {
            *error = QStringLiteral("画面尺寸 %1x%2 为奇数，NV12 不支持").arg(width).arg(height);
        }
        return false;
    }

    // 分辨率变了（例如换了显示器）就重建编码器
    if (encoder_ && (encoder_->width() != width || encoder_->height() != height))
        dropEncoder();

    // 惰性创建：第一次真正要发画面时才打开编码器
    if (!encoder_) {
        auto candidate = std::make_unique<H264Encoder>();
        if (!candidate->open(width, height, h264Fps_, h264Bitrate_, h264GopSeconds_)) {
            if (error)
                *error = candidate->lastError();
            return false;
        }
        encoder_       = std::move(candidate);
        forceKeyframe_ = true;   // 新编码器必须先出一个关键帧，解码端才能起步
    }

    QVector<H264EncodedFrame> encoded;
    const bool usedForce = forceKeyframe_;
    if (profiling_)
        codecClock_.restart();
    const bool encodedOk = encoder_->encodeFrame(
        reinterpret_cast<const uchar *>(nv12.constData()), nv12.size(), forceKeyframe_, encoded);
    if (profiling_)
        encodeUs_ = codecClock_.nsecsElapsed() / 1000;
    if (!encodedOk) {
        if (error)
            *error = encoder_->lastError();
        return false;
    }
    forceKeyframe_     = false;
    lastEncodeForced_  = usedForce;

    // 首帧后设真实码率 —— open 阶段的码率设置无效（见 bench_adaptive_bitrate），
    // 必须等编码器开始流式处理后再 setBitrate 一次。
    if (!initialBitrateApplied_) {
        if (encoder_->setBitrate(h264Bitrate_)) {
            initialBitrateApplied_ = true;
            adaptiveBitrate_       = h264Bitrate_;
        } else if (!encoder_->bitrateControlAvailable()) {
            initialBitrateApplied_ = true;
            codecNote_ = QStringLiteral("编码器未提供 ICodecAPI：码率与强制关键帧不可控"
                                        "（新观看者可能要等到下一个 GOP 才有画面）");
            const QString note = codecNote_;
            markReport([note](ProducerReport &r) { r.encoderNote = note; });
        }
    }

    if (out)
        *out = encoded;
    return true;
}

bool StreamProducer::encodeH264(const QImage &frame, QVector<H264EncodedFrame> *out,
                                QString *error)
{
    if (error)
        error->clear();
    if (frame.isNull())
        return false;

    const int width  = frame.width();
    const int height = frame.height();
    if (width <= 0 || height <= 0)
        return false;
    if ((width % 2) != 0 || (height % 2) != 0) {
        if (error) {
            *error = QStringLiteral("画面尺寸 %1x%2 为奇数，NV12 不支持").arg(width).arg(height);
        }
        return false;
    }

    const QImage source = (frame.format() == QImage::Format_ARGB32)
                              ? frame
                              : frame.convertToFormat(QImage::Format_ARGB32);
    if (profiling_)
        codecClock_.restart();
    const QByteArray nv12 = bgraToNv12(source.constBits(),
                                       static_cast<int>(source.bytesPerLine()), width, height);
    if (profiling_)
        convertUs_ = codecClock_.nsecsElapsed() / 1000;
    if (nv12.isEmpty()) {
        if (error)
            *error = QStringLiteral("BGRA -> NV12 转换失败");
        return false;
    }

    return encodeH264Nv12(nv12, width, height, out, error);
}

void StreamProducer::handleCaptureFailure(CaptureStatus status, const QString &error)
{
    retryCooldown_ = kRetryCooldownTicks;

    if (!captureInterrupted_) {
        captureInterrupted_ = true;
        const QString reason = error;
        markReport([reason](ProducerReport &r) {
            r.captureInterrupted = true;
            r.interruptedReason  = reason;
        });
    }

    if (status == CaptureStatus::RecoverableLost)
        return;   // 等桌面回来，继续重试

    if (++consecutiveFatalFailures_ >= kMaxConsecutiveFatalFailures) {
        consecutiveFatalFailures_ = 0;
        const QString reason = error;
        running_ = false;
        if (timer_)
            timer_->stop();
        markReport([reason](ProducerReport &r) {
            r.failedStop  = true;
            r.failedError = reason;
        });
    }
}

void StreamProducer::onTick()
{
    if (!running_ || paused_ || !targetsPresent_)
        return;

    qint64 periodUs = 0;
    if (profiling_) {
        periodUs = tickClock_.isValid() ? tickClock_.nsecsElapsed() / 1000 : 0;
        tickClock_.restart();
    }

    if (retryCooldown_ > 0) {
        --retryCooldown_;
        // 冷却拍不抓帧，但仍通知消费侧跑背压巡检（与旧 onTick 顺序一致）。
        publish(true);
        return;
    }

    const bool h264Path  = (codec_ == StreamCodec::H264);
    const bool needImage = previewImageRequired_ || !h264Path;

    QImage     frame;
    QByteArray nv12;
    int        nv12Width  = 0;
    int        nv12Height = 0;
    QString    error;

    convertUs_ = 0;
    encodeUs_  = 0;
    lastEncodeForced_ = false;

    if (profiling_)
        stageClock_.restart();
    const CaptureStatus status =
        needImage ? captureFrame(&frame, &error)
                  : captureFrameNv12(&nv12, &nv12Width, &nv12Height, &error);
    const qint64 captureUs = profiling_ ? stageClock_.nsecsElapsed() / 1000 : 0;

    if (status == CaptureStatus::NoNewFrame) {
        // 桌面无变化不是错误；光标快照仍随 report_ 更新（见 publish）。
        publish(true);
        return;
    }
    if (status != CaptureStatus::Ok) {
        handleCaptureFailure(status, error);
        publish(true);
        return;
    }

    // 成功一帧：清掉致命失败计数；若刚从「中断」里出来，通知恢复。
    consecutiveFatalFailures_ = 0;
    if (captureInterrupted_) {
        captureInterrupted_ = false;
        markReport([](ProducerReport &r) { r.captureResumed = true; });
    }

    StreamPacket packet;
    bool         havePacket = false;
    const QString pathName  = needImage ? QStringLiteral("QImage") : QStringLiteral("NV12");

    // 有界队列（容量 1）：如果上一帧还排在队列里没被消费，这一帧编码时就要抢占
    // 它的位置。H.264 参考链会在这里断开 ⇒ 本次必须编成 IDR（自包含），这样
    // 队列里换上去的新帧才能独立解码，也避免「丢了旧帧又丢新 P 帧」的饥饿。
    if (h264Path && queue_.size() >= queue_.capacity())
        forceKeyframe_ = true;

    if (h264Path) {
        QVector<H264EncodedFrame> encoded;
        QString                   encodeError;

        const int  frameWidth  = needImage ? frame.width() : nv12Width;
        const int  frameHeight = needImage ? frame.height() : nv12Height;
        const bool encodedOk   = needImage
                                     ? encodeH264(frame, &encoded, &encodeError)
                                     : encodeH264Nv12(nv12, nv12Width, nv12Height, &encoded,
                                                      &encodeError);
        if (encodedOk) {
            packet.kind   = StreamPacket::Kind::H264;
            packet.units  = std::move(encoded);
            packet.width  = frameWidth;
            packet.height = frameHeight;
            if (needImage) {
                packet.image = frame;
            } else if (!capturePathNoted_) {
                capturePathNoted_ = true;
                if (capturer_)
                    packet.captureNote = capturer_->nv12PathInfo();
            }
            if (lastEncodeForced_) {
                // 任何一次强制编码（含队列抢占触发的 IDR）都兑现了消费者当前的
                // 强制关键帧请求；epoch 不在这里清零 —— 这一帧本身可能被队列里
                // 更新的帧顶掉，后来的强制帧仍会带上同一个 epoch 直到真的送到。
                packet.keyframeEpoch = pendingKeyframeEpoch_;
            }
            havePacket = true;
        } else {
            // 编码器不可用：显式降级裸帧（同拍提示消费侧，之后不再逐帧重试）。
            codec_ = StreamCodec::RawFrames;
            dropEncoder();
            const QString reason = encodeError;
            markReport([reason](ProducerReport &r) {
                r.codecFallback  = true;
                r.fallbackReason = reason;
            });
            if (!needImage) {
                // 快速路径手上只有 NV12，补不出裸帧载荷（裸帧是 BGRA）⇒ 本拍丢弃。
                publish(true);
                return;
            }
            // needImage：同拍落入下方裸帧路径。
        }
    }

    if (!havePacket) {
        if (profiling_)
            stageClock_.restart();
        const QByteArray payload = encodeRawFrame(frame);
        if (profiling_)
            encodeUs_ = stageClock_.nsecsElapsed() / 1000;
        if (!payload.isEmpty()) {
            packet.kind       = StreamPacket::Kind::RawFrames;
            packet.image      = frame;
            packet.rawPayload = payload;
            packet.width      = frame.width();
            packet.height     = frame.height();
            havePacket        = true;
        }
    }

    if (havePacket) {
        const bool h264Packet = (packet.kind == StreamPacket::Kind::H264);
        const bool newIsKey   = h264Packet ? anyKeyframe(packet.units) : true;

        packet.captureUs = captureUs;
        packet.convertUs = convertUs_;
        packet.encodeUs  = encodeUs_;
        packet.periodUs  = periodUs;
        packet.perfPath  = pathName;

        const bool droppedOld = queue_.push(std::move(packet));
        if (droppedOld && h264Packet && !newIsKey) {
            // 理论上不可达（编码前已判队列非空并强制了 IDR）；保守兜底：
            // 不能把引用被丢帧的 P 帧放行，清队并让下一帧强制 IDR。
            queue_.clear();
            forceKeyframe_ = true;
        }
    }

    publish(true);
}

} // namespace lanrdp
