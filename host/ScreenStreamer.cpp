#include "host/ScreenStreamer.h"

#include "host/AdaptiveBitrate.h"
#include "net/Session.h"
#include "protocol/Cursor.h"
#include "protocol/Frame.h"
#include "protocol/H264Frame.h"
#include "protocol/ScreenFrame.h"

#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <utility>

namespace lanrdp {

ScreenStreamer::ScreenStreamer(QObject *parent)
    : QObject(parent)
{
    // 性能打点：环境变量开关，默认关。与「谁创建了这个对象」无关。
    profiling_ = qEnvironmentVariableIntValue("LANRDP_PERF") > 0;
}

ScreenStreamer::~ScreenStreamer()
{
    running_ = false;
    teardownProducer();
}

CaptureStatus ScreenStreamer::captureStatusForInitFailure(bool recoverable)
{
    return recoverable ? CaptureStatus::RecoverableLost : CaptureStatus::Failed;
}

// ---------------------------------------------------------------------------
// 生产者线程装配
// ---------------------------------------------------------------------------

void ScreenStreamer::ensureProducer()
{
    if (producer_)
        return;

    producerThread_ = new QThread();
    producerThread_->setObjectName(QStringLiteral("lanrdp-capture"));
    producer_ = new StreamProducer(this);
    producer_->moveToThread(producerThread_);
    producerThread_->start();

    StreamProducer::Config cfg;
    cfg.intervalMs           = intervalMs_;
    cfg.codec                = codec_;
    cfg.h264Fps              = h264Fps_;
    cfg.h264Bitrate          = h264Bitrate_;
    cfg.h264GopSeconds       = h264GopSeconds_;
    cfg.outputIndex          = outputIndex_;
    cfg.previewImageRequired = previewImageRequired_;
    cfg.gpuConversionEnabled = gpuConversionEnabled_;
    cfg.paused               = paused_;
    cfg.profiling            = profiling_;
    cfg.keyframeEpoch        = keyframeRequestEpoch_;
    cfg.source               = source_;
    producer_->configure(cfg);
}

void ScreenStreamer::teardownProducer()
{
    if (!producer_)
        return;

    if (producerThread_ && producerThread_->isRunning()) {
        StreamProducer *p = producer_;
        // 让生产者线程自己关编码器 / 抓屏器并配对 CoUninitialize，再退出事件循环。
        QMetaObject::invokeMethod(
            p, [p]() { p->shutdown(); }, Qt::BlockingQueuedConnection);
        producerThread_->quit();
        producerThread_->wait(5000);
    }
    delete producer_;
    producer_ = nullptr;
    delete producerThread_;
    producerThread_ = nullptr;
}

// ---------------------------------------------------------------------------
// 背压 / 积压口径（与旧实现一致的纯消费侧逻辑）
// ---------------------------------------------------------------------------

bool ScreenStreamer::targetAcceptsFrame(Session *session)
{
    if (!session)
        return false;

    const qint64 pending = pendingBytesFor(session);
    if (pending <= pendingLimitBytes()) {
        congestedSinceMs_.remove(session);
        return true;
    }

    if (!congestionClock_.isValid())
        congestionClock_.start();
    const qint64 now = congestionClock_.elapsed();

    const auto it = congestedSinceMs_.constFind(session);
    if (it == congestedSinceMs_.constEnd()) {
        congestedSinceMs_.insert(session, now);
        return false;
    }
    if (now - it.value() >= kMaxCongestionMs) {
        congestedSinceMs_.remove(session);
        droppedTargets_.append(session);
        return false;
    }
    return false;
}

void ScreenStreamer::checkCongestion()
{
    if (targets_.isEmpty())
        return;
    for (Session *target : std::as_const(targets_))
        targetAcceptsFrame(target);
    dropCongestedTargets();
}

void ScreenStreamer::dropCongestedTargets()
{
    if (droppedTargets_.isEmpty())
        return;
    const QVector<Session *> dead = droppedTargets_;
    droppedTargets_.clear();
    for (Session *session : dead) {
        targets_.removeAll(session);
        congestedSinceMs_.remove(session);
        awaitingKeyframe_.remove(session);
        emit targetCongested(session,
                             QStringLiteral("发送队列积压持续超过 %1 MB（%2 ms），已停止推帧")
                                 .arg(static_cast<double>(pendingLimitBytes()) / (1024.0 * 1024.0), 0,
                                      'f', 1)
                                 .arg(kMaxCongestionMs));
    }
}

qint64 ScreenStreamer::pendingLimitBytes() const
{
    if (effectiveCodec() != StreamCodec::H264)
        return kRawPendingLimitBytes;

    const int    bitrate = h264Bitrate_ > 0 ? h264Bitrate_ : 12 * 1000 * 1000;
    const qint64 limit   = static_cast<qint64>(bitrate / 8.0 * kH264PendingSeconds);
    return qBound(kMinPendingLimitBytes, limit, kRawPendingLimitBytes);
}

// ---------------------------------------------------------------------------
// 配置 / 生命周期
// ---------------------------------------------------------------------------

void ScreenStreamer::requestKeyframeForced()
{
    forceKeyframe_ = true;
    ++keyframeRequestEpoch_;
    if (producer_)
        producer_->requestKeyframe(keyframeRequestEpoch_);
}

void ScreenStreamer::clearEncoderMirror()
{
    encoderActive_          = false;
    encoderName_.clear();
    bitrateControlAvailable_ = false;
}

void ScreenStreamer::requestKeyframeThrottled()
{
    if (forceKeyframe_)
        return;

    if (!keyframeClock_.isValid())
        keyframeClock_.start();
    const qint64 now = keyframeClock_.elapsed();
    if (lastKeyframeRequestMs_ >= 0 && now - lastKeyframeRequestMs_ < kKeyframeRequestMinMs)
        return;

    lastKeyframeRequestMs_ = now;
    ++keyframeRequestCount_;
    requestKeyframeForced();
}

void ScreenStreamer::setIntervalMs(int ms)
{
    intervalMs_     = qMax(1, ms);
    baseIntervalMs_ = intervalMs_;
    adaptiveFps_    = 0;   // 基准变了，重置自适应 fps 跟踪
    if (producer_)
        producer_->setIntervalMs(intervalMs_);
}

void ScreenStreamer::applyIntervalMs(int ms)
{
    intervalMs_ = qMax(1, ms);
    if (producer_)
        producer_->setIntervalMs(intervalMs_);
}

void ScreenStreamer::setSource(FrameSource source)
{
    source_ = std::move(source);
    if (producer_)
        producer_->setSource(source_);
}

void ScreenStreamer::setPendingSource(std::function<qint64()> source)
{
    pendingSource_ = std::move(source);
}

void ScreenStreamer::setPendingSourceFor(Session *session, std::function<qint64()> source)
{
    if (!session)
        return;
    if (source)
        pendingSourceBySession_.insert(session, std::move(source));
    else
        pendingSourceBySession_.remove(session);
}

qint64 ScreenStreamer::pendingBytesFor(Session *session) const
{
    if (!session)
        return 0;
    const auto it = pendingSourceBySession_.constFind(session);
    if (it != pendingSourceBySession_.constEnd() && it.value())
        return it.value()();
    if (pendingSource_)
        return pendingSource_();
    return session->pendingBytes();
}

void ScreenStreamer::setCodec(StreamCodec codec)
{
    if (codec_ == codec)
        return;
    codec_ = codec;
    clearEncoderMirror();
    h264Warned_     = false;
    codecNote_.clear();
    adaptiveBitrate_ = 0;
    requestKeyframeForced();
    if (producer_)
        producer_->setCodec(codec);
}

void ScreenStreamer::setH264Params(int fps, int bitrateBps, int gopSeconds)
{
    h264Fps_        = qMax(1, fps);
    h264Bitrate_    = qMax(100000, bitrateBps);
    h264GopSeconds_ = gopSeconds;
    clearEncoderMirror();
    adaptiveBitrate_ = 0;
    requestKeyframeForced();
    if (producer_)
        producer_->setH264Params(h264Fps_, h264Bitrate_, h264GopSeconds_);
}

int ScreenStreamer::adaptiveBitrate() const
{
    return adaptiveBitrate_ > 0 ? adaptiveBitrate_ : h264Bitrate_;
}

void ScreenStreamer::addTarget(Session *session)
{
    if (!session || targets_.contains(session))
        return;
    targets_.append(session);
    cursorNeedsSync_.insert(session);
    requestKeyframeForced();
    if (producer_)
        producer_->setTargetsPresent(true);
}

void ScreenStreamer::removeTarget(Session *session)
{
    targets_.removeAll(session);
    congestedSinceMs_.remove(session);
    awaitingKeyframe_.remove(session);
    droppedTargets_.removeAll(session);
    cursorNeedsSync_.remove(session);
    pendingSourceBySession_.remove(session);
    if (targets_.isEmpty() && producer_) {
        producer_->setTargetsPresent(false);
        producer_->discardPendingFrames();
    }
}

void ScreenStreamer::clearTargets()
{
    targets_.clear();
    congestedSinceMs_.clear();
    awaitingKeyframe_.clear();
    droppedTargets_.clear();
    cursorNeedsSync_.clear();
    pendingSourceBySession_.clear();
    resetCursorState(false);
    if (producer_) {
        producer_->setTargetsPresent(false);
        producer_->discardPendingFrames();
    }
}

void ScreenStreamer::setOutputIndex(int index)
{
    if (outputIndex_ == index)
        return;

    outputIndex_ = index;
    resetCursorState(true);
    requestKeyframeForced();
    if (producer_)
        producer_->setOutputIndex(index);
}

void ScreenStreamer::requestKeyframe()
{
    requestKeyframeForced();
}

void ScreenStreamer::start()
{
    const bool wasRunning = running_;
    ensureProducer();
    running_ = true;
    producer_->setTargetsPresent(!targets_.isEmpty());
    if (!wasRunning)
        resetCursorState(false);
    producer_->start();
}

void ScreenStreamer::stop()
{
    running_ = false;
    resetCursorState(false);
    if (producer_) {
        producer_->discardPendingFrames();
        producer_->stop();
    }
}

void ScreenStreamer::setPreviewImageRequired(bool on)
{
    if (previewImageRequired_ == on)
        return;
    previewImageRequired_ = on;
    if (producer_)
        producer_->setPreviewImageRequired(on);
}

void ScreenStreamer::setGpuConversionEnabled(bool on)
{
    if (gpuConversionEnabled_ == on)
        return;
    gpuConversionEnabled_ = on;
    if (producer_)
        producer_->setGpuConversionEnabled(on);
}

void ScreenStreamer::setPaused(bool paused)
{
    if (paused_ == paused)
        return;

    paused_ = paused;

    if (paused_) {
        resetCursorState(true);
        if (producer_) {
            producer_->discardPendingFrames();
            producer_->setPaused(true);
        }
    } else {
        clearEncoderMirror();
        adaptiveBitrate_ = 0;   // 对应旧 dropEncoder()
        requestKeyframeForced();
        if (producer_)
            producer_->setPaused(false);
    }
}

void ScreenStreamer::setCurtain(bool on)
{
    if (curtained_ == on)
        return;
    curtained_ = on;

    if (on) {
        // 隐藏远端光标（同 setPaused），再请生产者合成黑帧 + 停拍。
        resetCursorState(true);
        paused_              = true;
        waitingCurtainFrame_ = true;
        if (producer_) {
            producer_->discardPendingFrames();
            producer_->enterCurtain();
        }
        return;
    }

    waitingCurtainFrame_ = false;
    paused_              = false;
    clearEncoderMirror();
    adaptiveBitrate_ = 0;   // 对应 dropEncoder()
    requestKeyframeForced();
    if (producer_)
        producer_->leaveCurtain();
}

void ScreenStreamer::resetStats()
{
    framesSent_ = 0;
    bytesSent_  = 0;
}

void ScreenStreamer::setProfilingEnabled(bool on)
{
    if (profiling_ == on)
        return;
    profiling_ = on;
    profileSamples_.clear();
    tickProfile_     = TickProfile{};
    lastInjectedRef_ = injectedCounter_ ? injectedCounter_() : 0;
    if (producer_)
        producer_->setProfilingEnabled(on);
}

void ScreenStreamer::setInjectedCounter(std::function<quint64()> counter)
{
    injectedCounter_ = std::move(counter);
    lastInjectedRef_ = injectedCounter_ ? injectedCounter_() : 0;
}

void ScreenStreamer::profileTickSnapshot()
{
    if (!profiling_)
        return;

    if (injectedCounter_) {
        const quint64 now = injectedCounter_();
        tickProfile_.injected = static_cast<qint64>(now - lastInjectedRef_);
        lastInjectedRef_      = now;
    }

    profileSamples_.append(tickProfile_);
    tickProfile_ = TickProfile{};
    if (profileSamples_.size() < kProfileSamples)
        return;

    using FieldGetter = std::function<qint64(const TickProfile &)>;
    const auto percentile = [this](const FieldGetter &getter, double q) -> qint64 {
        QVector<qint64> values;
        values.reserve(profileSamples_.size());
        for (const TickProfile &sample : std::as_const(profileSamples_))
            values.append(getter(sample));
        std::sort(values.begin(), values.end());
        const int last = values.size() - 1;
        const int idx  = qBound(0, static_cast<int>(q * last + 0.5), last);
        return values.at(idx);
    };

    qint64 periodSum = 0;
    qint64 injectSum = 0;
    for (const TickProfile &sample : std::as_const(profileSamples_)) {
        periodSum += sample.periodUs;
        injectSum += sample.injected;
    }
    const double n = static_cast<double>(profileSamples_.size());

    const auto toMs = [](qint64 us) { return QString::number(us / 1000.0, 'f', 1); };

    QString line = QStringLiteral("perf n=%1 period=%2ms inject=%3/tick path=%4 | ")
                       .arg(profileSamples_.size())
                       .arg(toMs(periodSum / static_cast<qint64>(n)))
                       .arg(QString::number(injectSum / n, 'f', 1))
                       .arg(perfPath_.isEmpty() ? QStringLiteral("?") : perfPath_);

    line += QStringLiteral("p50 capture=%1 convert=%2 encode=%3 send=%4 total=%5")
                .arg(toMs(percentile([](const TickProfile &s) { return s.captureUs; }, 0.5)),
                     toMs(percentile([](const TickProfile &s) { return s.convertUs; }, 0.5)),
                     toMs(percentile([](const TickProfile &s) { return s.encodeUs; }, 0.5)),
                     toMs(percentile([](const TickProfile &s) { return s.sendUs; }, 0.5)),
                     toMs(percentile([](const TickProfile &s) { return s.totalUs(); }, 0.5)));
    line += QStringLiteral(" | p95 capture=%1 convert=%2 encode=%3 send=%4 total=%5")
                .arg(toMs(percentile([](const TickProfile &s) { return s.captureUs; }, 0.95)),
                     toMs(percentile([](const TickProfile &s) { return s.convertUs; }, 0.95)),
                     toMs(percentile([](const TickProfile &s) { return s.encodeUs; }, 0.95)),
                     toMs(percentile([](const TickProfile &s) { return s.sendUs; }, 0.95)),
                     toMs(percentile([](const TickProfile &s) { return s.totalUs(); }, 0.95)));

    profileSamples_.clear();
    emit perfSample(line);
}

// ---------------------------------------------------------------------------
// 生产者报告 / 消费
// ---------------------------------------------------------------------------

void ScreenStreamer::applyReport(const ProducerReport &report)
{
    if (report.cursorReset)
        resetCursorState(true);
    if (report.outputIndexCorrected)
        outputIndex_ = report.correctedOutputIndex;

    if (report.captureInterrupted)
        emit captureInterrupted(report.interruptedReason);
    if (report.captureResumed)
        emit captureResumed();

    if (report.codecFallback) {
        codec_ = StreamCodec::RawFrames;
        clearEncoderMirror();
        if (!report.fallbackReason.isEmpty() && !h264Warned_) {
            h264Warned_ = true;
            emit codecFallback(report.fallbackReason);
        }
    }

    // 状态镜像（以生产者线程的最新值为准）
    encoderActive_           = report.h264Active;
    encoderName_             = report.encoderName;
    bitrateControlAvailable_ = report.bitrateControlAvailable;
    codecNote_               = report.codecNote;
    adaptiveBitrate_         = report.adaptiveBitrate;
    sourceInfo_              = report.sourceInfo;
    capturedRect_            = report.capturedRect;
    queueDropped_            = report.queueDropped;

    if (!report.encoderNote.isEmpty())
        emit encoderNote(report.encoderNote);

    if (report.failedStop) {
        running_ = false;
        resetCursorState(false);
        emit failed(report.failedError);
    }
}

void ScreenStreamer::onProducerReady()
{
    if (!producer_)
        return;
    producer_->clearNotifyPending();
    const ProducerReport report = producer_->takeReport();
    applyReport(report);

    if (!running_ || paused_ || waitingCurtainFrame_ || targets_.isEmpty()) {
        // 停机 / 暂停 / 无观看者期间产出的余帧一律丢弃。
        // 唯一例外：v11 隐私遮挡在暂停前特意合成的那一帧纯黑 IDR（packet.curtain）——
        // 放行恰好这一帧，之后生产者已停拍；其余（含暂停前余帧）照样丢弃。
        bool         gotCurtain = false;
        StreamPacket drop;
        while (producer_->takePacket(&drop)) {
            if (drop.curtain && running_ && !targets_.isEmpty() && (paused_ || waitingCurtainFrame_)) {
                deliverPacket(drop);
                gotCurtain = true;
            }
        }
        if (waitingCurtainFrame_ && (gotCurtain || report.curtainPrepared))
            waitingCurtainFrame_ = false;
        return;
    }

    if (!cursorNeedsSync_.isEmpty())
        syncCursorToNewTargets();

    checkCongestion();

    if (!report.coolingDown)
        applyAdaptiveStep();

    if (cursorSource_) {
        pollCursor(nullptr);
    } else if (report.cursorAvailable) {
        const CursorSnapshot snap = report.cursor;
        pollCursor(&snap);
    }

    if (paused_ || targets_.isEmpty()) {
        StreamPacket drop;
        while (producer_->takePacket(&drop)) {
        }
        return;
    }

    StreamPacket packet;
    while (producer_->takePacket(&packet)) {
        if (paused_ || targets_.isEmpty())
            break;
        deliverPacket(packet);
    }
}

// ---------------------------------------------------------------------------
// 扇出
// ---------------------------------------------------------------------------

void ScreenStreamer::deliverPacket(StreamPacket &packet)
{
    const bool h264 = (packet.kind == StreamPacket::Kind::H264);

    // 生产者回报的 keyframeEpoch 表示这次编码已兑现到哪一次请求。
    if (h264 && packet.keyframeEpoch != 0 && packet.keyframeEpoch >= keyframeRequestEpoch_)
        forceKeyframe_ = false;

    if (!packet.image.isNull()) {
        emit frameCaptured(packet.image);
    } else if (h264) {
        emit frameSizeChanged(QSize(packet.width, packet.height));
        if (!packet.captureNote.isEmpty())
            emit captureNote(packet.captureNote);
    }

    if (profiling_)
        stageClock_.restart();
    if (h264)
        sendH264Units(packet.units, packet.width, packet.height);
    else
        sendRawPayload(packet.rawPayload);

    if (profiling_) {
        TickProfile tp;
        tp.captureUs = packet.captureUs;
        tp.convertUs = packet.convertUs;
        tp.encodeUs  = packet.encodeUs;
        tp.periodUs  = packet.periodUs;
        tp.sendUs    = stageClock_.nsecsElapsed() / 1000;
        perfPath_    = packet.perfPath;
        tickProfile_ = tp;
        profileTickSnapshot();
    }
}

void ScreenStreamer::sendH264Units(const QVector<H264EncodedFrame> &units, int width, int height)
{
    for (const H264EncodedFrame &unit : std::as_const(units)) {
        H264Frame h264;
        h264.width     = static_cast<quint32>(width);
        h264.height    = static_cast<quint32>(height);
        h264.keyframe  = unit.keyframe;
        h264.bitstream = unit.bitstream;

        const QByteArray payload = encodeH264Frame(h264);
        if (payload.isEmpty())
            continue;

        int pushed = 0;
        for (Session *target : std::as_const(targets_)) {
            if (!targetAcceptsFrame(target)) {
                awaitingKeyframe_.insert(target);
                continue;
            }
            if (awaitingKeyframe_.contains(target)) {
                if (!unit.keyframe) {
                    requestKeyframeThrottled();
                    continue;
                }
                awaitingKeyframe_.remove(target);
            }
            target->sendFrame(static_cast<std::uint8_t>(FrameType::ScreenFrameH264), payload);
            ++pushed;
            bytesSent_ += static_cast<quint64>(payload.size());
        }
        dropCongestedTargets();
        if (pushed > 0)
            ++framesSent_;
    }
}

void ScreenStreamer::sendRawPayload(const QByteArray &payload)
{
    if (payload.isEmpty())
        return;

    int pushed = 0;
    for (Session *target : std::as_const(targets_)) {
        if (targetAcceptsFrame(target)) {
            target->sendFrame(static_cast<std::uint8_t>(FrameType::ScreenFrameRaw), payload);
            ++pushed;
            bytesSent_ += static_cast<quint64>(payload.size());
        }
    }
    dropCongestedTargets();
    if (pushed > 0)
        ++framesSent_;
}

// ---------------------------------------------------------------------------
// 自适应
// ---------------------------------------------------------------------------

void ScreenStreamer::applyAdaptiveStep()
{
    if (!producer_)
        return;

    const bool h264 = (codec_ == StreamCodec::H264);
    if (targets_.isEmpty() || (h264 && !encoderActive_))
        return;

    // S4-1：自适应信号按目标独立判定 —— 已超逐目标上限（本轮会被跳帧）或正在等
    // 关键帧的目标不参与全局码率 / 帧率调节，避免单个慢端把所有人的画面拉低、
    // 又靠「降码率→排空」把它自己的 5 s 拥塞计时清零而永远不被踢出。
    // 例外：全部目标都处于上述状态时回退到全体 max，不掩盖真正的全网拥塞。
    qint64       maxAll      = 0;
    qint64       maxEligible = 0;
    bool         anyEligible = false;
    const qint64 limit       = pendingLimitBytes();
    for (Session *target : std::as_const(targets_)) {
        if (!target)
            continue;
        const qint64 pending = pendingBytesFor(target);
        maxAll = qMax(maxAll, pending);
        if (pending > limit || awaitingKeyframe_.contains(target))
            continue;
        anyEligible = true;
        maxEligible = qMax(maxEligible, pending);
    }
    const qint64 maxPending = anyEligible ? maxEligible : maxAll;

    const int curBitrate = adaptiveBitrate_ > 0 ? adaptiveBitrate_ : h264Bitrate_;
    const int curFps = adaptiveFps_ > 0 ? adaptiveFps_ : qMax(1, 1000 / qMax(1, intervalMs_));

    AdaptiveParams params =
        deriveAdaptiveParams(h264Bitrate_, 1000 / qMax(1, baseIntervalMs_));
    params.bitrateAdjustable = h264 && encoderActive_ && bitrateControlAvailable_;

    const AdaptiveState cur{curBitrate, curFps};
    const AdaptiveState next = adaptStep(maxPending, cur, params);

    if (next.bitrateBps != curBitrate) {
        if (h264 && encoderActive_) {
            // 码率在编码器线程里改；是否被接受由下一份报告回写 adaptiveBitrate_。
            producer_->applyAdaptiveBitrate(next.bitrateBps);
        }
    }
    if (next.fps != curFps) {
        adaptiveFps_ = next.fps;
        applyIntervalMs(1000 / next.fps);
    }
}

// ---------------------------------------------------------------------------
// 远端光标
// ---------------------------------------------------------------------------

void ScreenStreamer::setCursorSource(CursorSource source)
{
    cursorSource_ = std::move(source);
}

void ScreenStreamer::resetCursorState(bool hideRemote)
{
    if (hideRemote && cursorPosKnown_ && cursorVisible_ && !targets_.isEmpty()) {
        CursorPos hide;
        hide.visible = false;
        const QByteArray payload = encodeCursorPos(hide);
        for (Session *target : std::as_const(targets_)) {
            if (target)
                target->sendFrame(static_cast<std::uint8_t>(FrameType::CursorPos), payload);
        }
    }
    cursorPosKnown_   = false;
    cursorVisible_    = false;
    cursorNx_         = 0;
    cursorNy_         = 0;
    cursorShapeRev_   = 0;
    cursorShapeCache_.clear();
}

void ScreenStreamer::pollCursor(const CursorSnapshot *builtin)
{
    CursorSnapshot snap;
    if (cursorSource_) {
        if (!cursorSource_(&snap))
            return;
    } else if (builtin) {
        snap = *builtin;
    } else {
        return;
    }
    applyCursorSnapshot(snap);
}

void ScreenStreamer::applyCursorSnapshot(const CursorSnapshot &snap)
{
    if (!snap.valid)
        return;

    const bool posChanged = !cursorPosKnown_ || snap.visible != cursorVisible_
                            || snap.nx != cursorNx_ || snap.ny != cursorNy_;
    if (posChanged) {
        cursorPosKnown_ = true;
        cursorVisible_  = snap.visible;
        cursorNx_       = snap.nx;
        cursorNy_       = snap.ny;

        CursorPos pos;
        pos.visible = cursorVisible_;
        pos.nx      = cursorNx_;
        pos.ny      = cursorNy_;
        const QByteArray payload = encodeCursorPos(pos);
        for (Session *target : std::as_const(targets_)) {
            if (target)
                target->sendFrame(static_cast<std::uint8_t>(FrameType::CursorPos), payload);
        }
    }

    if (snap.shapeRev != 0 && snap.shapeRev != cursorShapeRev_) {
        const QByteArray payload = encodeCursorShape(snap.shape);
        if (payload.isEmpty())
            return;
        cursorShapeRev_   = snap.shapeRev;
        cursorShapeCache_ = payload;
        for (Session *target : std::as_const(targets_)) {
            if (target)
                target->sendFrame(static_cast<std::uint8_t>(FrameType::CursorShape), payload);
        }
    }
}

void ScreenStreamer::syncCursorToNewTargets()
{
    const QSet<Session *> pending = cursorNeedsSync_;
    cursorNeedsSync_.clear();
    for (Session *session : pending) {
        if (!session || !targets_.contains(session))
            continue;
        if (!cursorShapeCache_.isEmpty())
            session->sendFrame(static_cast<std::uint8_t>(FrameType::CursorShape), cursorShapeCache_);
        if (cursorPosKnown_) {
            CursorPos pos;
            pos.visible = cursorVisible_;
            pos.nx      = cursorNx_;
            pos.ny      = cursorNy_;
            session->sendFrame(static_cast<std::uint8_t>(FrameType::CursorPos), encodeCursorPos(pos));
        }
    }
}

} // namespace lanrdp
