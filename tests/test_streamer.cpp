#include <QtTest/QtTest>

#include <QTcpServer>
#include <QTcpSocket>

#include "host/ScreenCapturer.h"
#include "host/ScreenStreamer.h"
#include "net/Session.h"
#include "protocol/Cursor.h"
#include "protocol/Frame.h"
#include "protocol/H264Frame.h"
#include "protocol/ScreenFrame.h"
#include "viewer/H264Decoder.h"

#include <QElapsedTimer>
#include <QThread>
#include <QTimer>

#include <atomic>

// 抓屏流分发到 Session
class TestStreamer : public QObject
{
    Q_OBJECT

private slots:
    void dispatchesEncodedFramesToTargets();
    void doesNotCaptureWithoutTargets();
    void backlogLowersBitrate();
    void noBacklogKeepsConfiguredBitrate();
    void backlogAtMinBitrateHalvesFps();

    // 抓屏失效后必须能自愈（这条用例此前完全缺失）
    void recoversAfterRecoverableCaptureLoss();
    void keepsRetryingWhileRecoverableLossPersists();
    void stopsAfterRepeatedFatalFailures();
    void noNewFrameIsNotAFailure();
    void initFailureIsRecoverableOnlyWhenMarkedSo();

    // 发送侧背压：慢目标被跳过、不影响快目标、持续超标被断开、裸帧也降帧率
    void congestedTargetIsSkipped();
    void congestionDoesNotAffectHealthyTarget();
    void persistentlyCongestedTargetIsDropped();
    void congestionDetectedWithoutNewFrames();
    void rawPathAlsoThrottlesFps();

    // S4-1：自适应信号按目标独立判定（超上限 / 等关键帧的慢端不参与全局调节，
    // 全部目标都超上限时回退全体 max）
    void congestedTargetDoesNotLowerGlobalBitrate();
    void allTargetsCongestedStillLowersBitrate();
    void eligibleTargetBacklogStillAdapts();

    // 背压阈值必须按编码方式分口径（裸帧一帧 33 MB，H.264 一帧几十 KB）
    void pendingLimitTracksCodecAndBitrate();

    // H.264 下跳帧会断参考链：恢复时必须从关键帧重新起步，不能盲放 P 帧
    void congestedH264TargetResyncsThroughKeyframe();

    // NV12 快速路径：不产出 QImage（省掉一次 33 MB 往返），但尺寸与帧照旧
    void h264FastPathSkipsImageButReportsSize();
    void previewRequestBringsBackImagePath();

    // H.264 编码失败后必须显式降级并停止重试（帧类型不得逐帧抖动）
    void h264FailureSwitchesToRawAndStopsRetrying();
    void codecFallbackIsEmittedExactlyOnce();
    void reselectingH264AfterFallbackRetries();

    // 多屏：换输出必须强制 IDR、同值不去抖、换屏不打断流
    void switchingOutputRequestsKeyframe();
    void switchingToSameOutputIsNoop();
    void requestKeyframeIsConsumedByNextFrame();
    void switchingOutputKeepsFramesFlowing();

    // 隐私遮挡：暂停期间不抓不发，恢复必须强制 IDR
    void pauseStopsFramesAndResumeForcesKeyframe();
    // v11 隐私遮挡：进入时发恰好一帧纯黑 IDR，之后不抓不发；解除重建编码器
    void curtainSendsSingleBlackKeyframeThenStops();

    // 远端光标（v8）：位置 / 形状是状态帧，只在变化时广播；新目标补发；暂停收起
    void cursorStateBroadcastOnlyWhenChanged();
    void pauseHidesCursorAndResumeResends();
    void newTargetGetsCurrentCursorState();

    // ---- P33：拆两条线程（采集+编码 / socket+注入）----
    // 有界帧队列（容量 1）：满时丢最旧，绝不无界积压
    void frameQueueIsBoundedAndDropsOldest();
    // 抓屏（含编码）必须跑在生产者线程，而不是宿主线程
    void captureRunsOnProducerThread();
    // 慢抓屏不得把宿主线程的事件循环一起堵住
    void slowCaptureDoesNotBlockHostThread();
    // 析构要等生产者收尾，但有界（慢抓屏期间也不能卡死）
    void destructorStopsProducerBounded();
    // 停止后不再产出帧；重启能恢复
    void stopStopsProductionAndRestartResumes();
};

namespace {

QImage makeImage(int width, int height)
{
    QImage image(width, height, QImage::Format_ARGB32);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            image.setPixel(x, y, qRgba(x % 256, y % 256, (x + y) % 256, 255));
        }
    }
    return image;
}

// 建立 loopback 连接，返回 server 侧的 socket（被控端推送目标）。client 保持连接。
QTcpSocket *makeLoopbackServerSide(QTcpServer *server, QTcpSocket *client)
{
    if (!server->listen(QHostAddress::LocalHost, 0))
        return nullptr;
    client->connectToHost(QHostAddress::LocalHost, server->serverPort());
    if (!client->waitForConnected(3000))
        return nullptr;
    if (!server->waitForNewConnection(3000))
        return nullptr;
    return server->nextPendingConnection();
}

struct CursorTally
{
    int     pos        = 0;
    int     shape      = 0;
    int     bad        = 0;
    bool    lastVisible = false;
    quint16 lastNx      = 0;
    quint16 lastNy      = 0;
    quint16 lastNormW   = 0;
    quint16 lastNormH   = 0;
};

// 解析流里的光标帧（其余帧跳过）：用于断言「只发一次 / 何时重发」。
CursorTally tallyCursorFrames(const QByteArray &bytes)
{
    CursorTally  t;
    QByteArray   copy = bytes;
    qsizetype    consumed = 0;
    lanrdp::Frame frame;
    while (lanrdp::Frame::tryParse(copy, &frame, &consumed) == lanrdp::ParseStatus::Ok) {
        if (frame.type == static_cast<quint8>(lanrdp::FrameType::CursorPos)) {
            const auto pos = lanrdp::decodeCursorPos(frame.payload);
            if (pos) {
                ++t.pos;
                t.lastVisible = pos->visible;
                t.lastNx      = pos->nx;
                t.lastNy      = pos->ny;
            } else {
                ++t.bad;
            }
        } else if (frame.type == static_cast<quint8>(lanrdp::FrameType::CursorShape)) {
            const auto shape = lanrdp::decodeCursorShape(frame.payload);
            if (shape) {
                ++t.shape;
                t.lastNormW = shape->normW;
                t.lastNormH = shape->normH;
            } else {
                ++t.bad;
            }
        }
        copy.remove(0, consumed);
        consumed = 0;
    }
    return t;
}

// 解析一段字节流里的全部 SCREEN_FRAME_H264 帧（不完整的尾帧直接忽略）。
QVector<lanrdp::H264Frame> collectH264Frames(const QByteArray &bytes)
{
    QVector<lanrdp::H264Frame> out;
    QByteArray                 copy = bytes;
    qsizetype                  consumed = 0;
    lanrdp::Frame              frame;
    while (lanrdp::Frame::tryParse(copy, &frame, &consumed) == lanrdp::ParseStatus::Ok) {
        if (frame.type == static_cast<quint8>(lanrdp::FrameType::ScreenFrameH264)) {
            if (const auto h264 = lanrdp::decodeH264Frame(frame.payload))
                out.append(*h264);
        }
        copy.remove(0, consumed);
        consumed = 0;
    }
    return out;
}

} // namespace

void TestStreamer::dispatchesEncodedFramesToTargets()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(client.waitForConnected(3000));
    QVERIFY(server.waitForNewConnection(3000));

    QTcpSocket *serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);

    lanrdp::Session session(serverSide);  // 被控端侧的推送目标

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    const QImage expected = makeImage(64, 48);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&expected](QImage *out) {
        *out = expected;
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&session);
    QCOMPARE(streamer.targetCount(), 1);

    streamer.start();
    QVERIFY(streamer.isRunning());

    const int expectedSize = lanrdp::kRawFrameHeaderSize + 64 * 48 * 4;
    QTRY_VERIFY_WITH_TIMEOUT(received.size() >= expectedSize, 5000);

    streamer.stop();
    QVERIFY(!streamer.isRunning());

    lanrdp::Frame frame;
    qsizetype     consumed = 0;
    QCOMPARE(lanrdp::Frame::tryParse(received, &frame, &consumed), lanrdp::ParseStatus::Ok);
    QCOMPARE(frame.type, static_cast<quint8>(lanrdp::FrameType::ScreenFrameRaw));

    const QImage decoded = lanrdp::decodeRawFrame(frame.payload);
    QVERIFY(!decoded.isNull());
    QCOMPARE(decoded.size(), expected.size());
    QCOMPARE(decoded.pixel(7, 9), expected.pixel(7, 9));

    QVERIFY(streamer.framesSent() >= 1);
    QVERIFY(streamer.bytesSent() >= static_cast<quint64>(frame.payload.size()));
}

// 快速路径（H.264 + 不要 QImage）必须：
// ① 不再 emit frameCaptured —— 那正是被省掉的那张 33 MB 图；
// ② 仍然报帧尺寸 —— 状态栏的分辨率读数全靠它，缺了就是「连上了但分辨率空白」；
// ③ 帧照常发出去 —— 省成本不能省功能。
void TestStreamer::h264FastPathSkipsImageButReportsSize()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(client.waitForConnected(3000));
    QVERIFY(server.waitForNewConnection(3000));

    QTcpSocket *serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);

    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    const QImage expected = makeImage(64, 48);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&expected](QImage *out) {
        *out = expected;
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);

    QSignalSpy imageSpy(&streamer, &lanrdp::ScreenStreamer::frameCaptured);
    QSignalSpy sizeSpy(&streamer, &lanrdp::ScreenStreamer::frameSizeChanged);
    QVERIFY(imageSpy.isValid());
    QVERIFY(sizeSpy.isValid());

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(sizeSpy.count() >= 1, 5000);

    // 第一拍：尺寸到了，图没到 —— 这就是快速路径的定义
    QCOMPARE(sizeSpy.at(0).at(0).toSize(), QSize(64, 48));
    QCOMPARE(imageSpy.count(), 0);

    streamer.stop();
}

// 预览要 QImage 时必须老老实实回到老路 —— 否则预览窗口永远收不到帧，
// 而那种「开关点了没反应」的失效最难解释。
void TestStreamer::previewRequestBringsBackImagePath()
{
    const QImage expected = makeImage(32, 32);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&expected](QImage *out) {
        *out = expected;
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.setPreviewImageRequired(true);

    QSignalSpy imageSpy(&streamer, &lanrdp::ScreenStreamer::frameCaptured);
    QVERIFY(imageSpy.isValid());

    // 没有目标就不抓帧，所以得挂一个（内容不重要，只要 tick 会跑）
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(client.waitForConnected(3000));
    QVERIFY(server.waitForNewConnection(3000));
    QTcpSocket *serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(imageSpy.count() >= 1, 5000);
    QCOMPARE(imageSpy.at(0).at(0).value<QImage>().size(), expected.size());

    streamer.stop();
}

void TestStreamer::doesNotCaptureWithoutTargets()
{
    int calls = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&calls](QImage *out) {
        ++calls;
        *out = makeImage(4, 4);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);

    streamer.start();
    QTest::qWait(120);
    streamer.stop();

    QCOMPARE(calls, 0);  // 没有观看者就不该抓屏
}

// 积压超水位时，自适应码率应下降（保流畅优先，降码率）。
void TestStreamer::backlogLowersBitrate()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(30);
    streamer.setH264Params(30, 8 * 1000 * 1000, 2);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.setPendingSource([]() { return qint64(3 * 1024 * 1024); });  // 超水位 2MB
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);   // 编码器已创建
    QTRY_VERIFY_WITH_TIMEOUT(streamer.adaptiveBitrate() < 8 * 1000 * 1000, 5000);
    streamer.stop();
}

// 无积压时不降码率，保持用户设的值。
void TestStreamer::noBacklogKeepsConfiguredBitrate()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(30);
    streamer.setH264Params(30, 8 * 1000 * 1000, 2);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.setPendingSource([]() { return qint64(0); });  // 无积压
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    QTest::qWait(200);  // 给几个 tick 的机会，确认不降
    QCOMPARE(streamer.adaptiveBitrate(), 8 * 1000 * 1000);
    streamer.stop();
}

// 码率已到下限仍积压时，降帧率（抓帧间隔翻倍）。
void TestStreamer::backlogAtMinBitrateHalvesFps()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(50);                            // 基准 20fps
    streamer.setH264Params(20, 1 * 1000 * 1000, 2);        // 1M：一个 tick 降到 500k 下限
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.setPendingSource([]() { return qint64(3 * 1024 * 1024); });
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    // 码率 1M→500k（下限），再降帧率 20→10，间隔 50ms→100ms
    QTRY_COMPARE_WITH_TIMEOUT(streamer.intervalMs(), 100, 5000);
    streamer.stop();
}

// ---------------------------------------------------------------------------
// 抓屏失效后的自愈
//
// 病灶：`onTick` 抓到第一个错误就 `stop()`，且 `captureFrame` 只在
// `capturer_ == nullptr` 时初始化 ⇒ 死掉的 DXGI 复制对象**永不重建**。而 ACCESS_LOST
// 恰恰是 UAC 安全桌面 / 锁屏解锁 / 分辨率变化 / 显示器唤醒时的**日常**返回值 ——
// 净结果就是「弹一次 UAC，画面永久冻结，只能重启程序」。
//
// 下面四条就是这条缺陷的守卫。
// ---------------------------------------------------------------------------

// ① 可恢复失效（ACCESS_LOST 一类）→ 必须自行恢复并重新推帧，不得停流。
void TestStreamer::recoversAfterRecoverableCaptureLoss()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int calls = 0;
    int interrupted = 0, resumed = 0, failedCount = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&calls](QImage *out) {
        ++calls;
        if (calls <= 2)  // 前两次模拟「UAC 弹了一下」
            return lanrdp::CaptureStatus::RecoverableLost;
        *out = makeImage(32, 24);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::captureInterrupted,
                     [&interrupted](const QString &) { ++interrupted; });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::captureResumed,
                     [&resumed]() { ++resumed; });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::failed,
                     [&failedCount](const QString &) { ++failedCount; });
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.framesSent() >= 1, 5000);  // 失效之后又推上帧了

    QVERIFY2(streamer.isRunning(),
             "抓屏短暂失效后必须继续运行 —— 旧实现在这里 stop()，画面就永久冻死了");
    QVERIFY(interrupted >= 1);
    QVERIFY(resumed >= 1);
    QCOMPARE(failedCount, 0);  // 可恢复的失效不该被当成「放弃」
    streamer.stop();
}

// ② 可恢复失效**持续存在**时也不放弃 —— 锁屏可能长达数分钟。
void TestStreamer::keepsRetryingWhileRecoverableLossPersists()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int interrupted = 0, failedCount = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *) { return lanrdp::CaptureStatus::RecoverableLost; });
    streamer.setIntervalMs(10);
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::captureInterrupted,
                     [&interrupted](const QString &) { ++interrupted; });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::failed,
                     [&failedCount](const QString &) { ++failedCount; });
    streamer.addTarget(&session);

    streamer.start();
    QTest::qWait(500);  // 期间会失败很多次

    QVERIFY2(streamer.isRunning(),
             "可恢复失效持续存在时也不能停流 —— 锁屏能持续数分钟，停了就再也回不来");
    QCOMPARE(failedCount, 0);
    QCOMPARE(interrupted, 1);  // 只在「中断」跳变点发一次，不刷屏
    streamer.stop();
}

// ③ 非可恢复失败（配置 / 资源类）连续 N 次仍无起色才停 —— 保留既有 failed 语义。
void TestStreamer::stopsAfterRepeatedFatalFailures()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int interrupted = 0, failedCount = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *) { return lanrdp::CaptureStatus::Failed; });
    streamer.setIntervalMs(10);
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::captureInterrupted,
                     [&interrupted](const QString &) { ++interrupted; });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::failed,
                     [&failedCount](const QString &) { ++failedCount; });
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.isRunning(), 5000);  // 最终确实放弃了

    QCOMPARE(failedCount, 1);
    QVERIFY(interrupted >= 1);      // 放弃之前应当先报过「中断」
    QCOMPARE(streamer.framesSent(), quint64(0));
    streamer.stop();                // 幂等
}

// ④ 「桌面无变化」不是失败 —— 回归护栏（不能把超时也当成失效）。
void TestStreamer::noNewFrameIsNotAFailure()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int interrupted = 0, failedCount = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *) { return lanrdp::CaptureStatus::NoNewFrame; });
    streamer.setIntervalMs(10);
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::captureInterrupted,
                     [&interrupted](const QString &) { ++interrupted; });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::failed,
                     [&failedCount](const QString &) { ++failedCount; });
    streamer.addTarget(&session);

    streamer.start();
    QTest::qWait(200);

    QVERIFY(streamer.isRunning());
    QCOMPARE(interrupted, 0);
    QCOMPARE(failedCount, 0);
    streamer.stop();
}

// 「创建即失败」也得分档：可恢复的（启动时锁屏 / 被远控软件独占显示输出）必须映射成
// RecoverableLost，才能走「限频重试、不停流」那条路；否则连续几次就被判死、要手动重启监听。
void TestStreamer::initFailureIsRecoverableOnlyWhenMarkedSo()
{
    QCOMPARE(lanrdp::ScreenStreamer::captureStatusForInitFailure(true),
             lanrdp::CaptureStatus::RecoverableLost);
    QCOMPARE(lanrdp::ScreenStreamer::captureStatusForInitFailure(false),
             lanrdp::CaptureStatus::Failed);
}

// ---------------------------------------------------------------------------
// 发送侧背压
//
// 病灶：`onTick` 向每个 target **无条件**推帧，从不看 `pendingBytes()`。
// 4K 裸帧一帧 ≈ 33 MB，按 10 fps 推给一个接收慢的对端 ⇒ 每秒数百 MB 堆在
// socket 写缓冲里，几秒就把被控端进程拖到 OOM。
// 下面四条守卫「跳过慢目标 / 不影响快目标 / 持续超标断开 / 裸帧也降帧率」。
// ---------------------------------------------------------------------------

// 积压超上限的目标：本帧跳过（它收到的字节数不因推帧而增长）。
void TestStreamer::congestedTargetIsSkipped()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(640, 480); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(10);
    // 积压远超 8 MB 上限。
    streamer.setPendingSource([]() { return qint64(64 * 1024 * 1024); });
    streamer.addTarget(&session);

    streamer.start();
    QTest::qWait(200);
    streamer.stop();

    QCOMPARE(streamer.framesSent(), quint64(0));  // 一帧都没推出去
}

// 一个目标拥塞不得影响另一个健康目标（背压是**每目标**判，不是全局）。
void TestStreamer::congestionDoesNotAffectHealthyTarget()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(64, 48); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(10);
    streamer.setPendingSource([]() { return qint64(0); });  // 健康：无积压
    streamer.addTarget(&session);

    streamer.start();
    const int expectedSize = lanrdp::kRawFrameHeaderSize + 64 * 48 * 4;
    QTRY_VERIFY_WITH_TIMEOUT(received.size() >= expectedSize, 5000);
    streamer.stop();

    QVERIFY(streamer.framesSent() >= 1);  // 健康目标照收
}

// 持续超标 ⇒ 断开该目标，且发出 failed（只断超标那条）。
void TestStreamer::persistentlyCongestedTargetIsDropped()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int failedCount = 0;
    QString failReason;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(64, 48); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(20);
    streamer.setPendingSource([]() { return qint64(64 * 1024 * 1024); });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::targetCongested,
                     [&failedCount, &failReason](lanrdp::Session *, const QString &why) {
                         ++failedCount;
                         failReason = why;
                     });
    streamer.addTarget(&session);

    streamer.start();
    // 超标后按**墙钟**计时，满 5 秒即放弃 —— 与抓帧间隔、出帧率都无关。
    QTRY_VERIFY_WITH_TIMEOUT(failedCount >= 1, 8000);
    streamer.stop();

    QVERIFY(!failReason.isEmpty());
}

// 桌面静止（连续 NoNewFrame）时也必须能识别持续积压。
// 判定若只挂在「有帧要发」的路径上，卡死的接收端会一直占着会话槽不被断开。
void TestStreamer::congestionDetectedWithoutNewFrames()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int failedCount = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *) { return lanrdp::CaptureStatus::NoNewFrame; });
    streamer.setIntervalMs(20);
    streamer.setPendingSource([]() { return qint64(64 * 1024 * 1024); });
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::targetCongested,
                     [&failedCount](lanrdp::Session *, const QString &) { ++failedCount; });
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(failedCount >= 1, 8000);
    streamer.stop();

    QVERIFY(failedCount >= 1);
    QCOMPARE(streamer.framesSent(), quint64(0));  // 一帧都没产出，判定照样成立
}

// 裸帧路径也必须参与背压（降帧率，而不是像 H.264 那样降码率）。
void TestStreamer::rawPathAlsoThrottlesFps()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(50);                       // 基准 20fps
    streamer.setCodec(lanrdp::StreamCodec::RawFrames); // 裸帧
    streamer.setPendingSource([]() { return qint64(3 * 1024 * 1024); });  // 超水位 2MB
    streamer.addTarget(&session);

    streamer.start();
    // 裸帧无码率可降 ⇒ 应直接降帧率：间隔 50ms → 100ms
    QTRY_COMPARE_WITH_TIMEOUT(streamer.intervalMs(), 100, 5000);
    streamer.stop();
}

// ---------------------------------------------------------------------------
// S4-1：自适应信号按目标独立判定
//
// 病灶：applyAdaptiveStep 取**全体目标** pendingBytes 的 max。一个超上限
// （已被逐目标跳帧）或正在等关键帧的慢端，其积压会把全局码率 / 帧率一路砍到
// 地板（0.5 Mbps / 5 fps），其余健康观众跟着掉质；同时「降码率→排空」还会把
// 慢端自己的 5 s 拥塞计时清零，使它永远不被踢出。
// ---------------------------------------------------------------------------

// 单个慢端超上限：它被跳帧，但不得把全局码率 / 帧率拉低。
void TestStreamer::congestedTargetDoesNotLowerGlobalBitrate()
{
    QTcpServer serverA, serverB;
    QTcpSocket clientA, clientB;
    QTcpSocket *sideA = makeLoopbackServerSide(&serverA, &clientA);
    QTcpSocket *sideB = makeLoopbackServerSide(&serverB, &clientB);
    QVERIFY(sideA != nullptr);
    QVERIFY(sideB != nullptr);
    lanrdp::Session fast(sideA), slow(sideB);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(30);
    streamer.setH264Params(30, 8 * 1000 * 1000, 2);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    // fast 无积压；slow 3 MB > 逐目标上限（8 Mbps × 0.75 s = 750 KB）⇒ 会被跳帧
    streamer.setPendingSourceFor(&fast, []() { return qint64(0); });
    streamer.setPendingSourceFor(&slow, []() { return qint64(3 * 1024 * 1024); });
    streamer.addTarget(&fast);
    streamer.addTarget(&slow);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(streamer.targetAwaitsKeyframe(&slow), 5000);
    QTest::qWait(300);   // 多给几个 tick，确认全局码率 / 帧率没有被慢端拉动

    QCOMPARE(streamer.adaptiveBitrate(), 8 * 1000 * 1000);
    QCOMPARE(streamer.intervalMs(), 30);
    streamer.stop();
}

// 全部目标都超上限：回退全体 max，不掩盖真正的全网拥塞。
void TestStreamer::allTargetsCongestedStillLowersBitrate()
{
    QTcpServer serverA, serverB;
    QTcpSocket clientA, clientB;
    QTcpSocket *sideA = makeLoopbackServerSide(&serverA, &clientA);
    QTcpSocket *sideB = makeLoopbackServerSide(&serverB, &clientB);
    QVERIFY(sideA != nullptr);
    QVERIFY(sideB != nullptr);
    lanrdp::Session a(sideA), b(sideB);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(30);
    streamer.setH264Params(30, 8 * 1000 * 1000, 2);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.setPendingSourceFor(&a, []() { return qint64(3 * 1024 * 1024); });
    streamer.setPendingSourceFor(&b, []() { return qint64(4 * 1024 * 1024); });
    streamer.addTarget(&a);
    streamer.addTarget(&b);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    // 断言在 5 s 踢出之前完成：全部目标都超上限时照样降码率
    QTRY_VERIFY_WITH_TIMEOUT(streamer.adaptiveBitrate() < 8 * 1000 * 1000, 3000);
    streamer.stop();
}

// 未超上限的目标（哪怕积压高于高水位）仍然照常触发自适应 —— 排除逻辑不能把
// 正常信号一起过滤掉。
void TestStreamer::eligibleTargetBacklogStillAdapts()
{
    QTcpServer serverA, serverB;
    QTcpSocket clientA, clientB;
    QTcpSocket *sideA = makeLoopbackServerSide(&serverA, &clientA);
    QTcpSocket *sideB = makeLoopbackServerSide(&serverB, &clientB);
    QVERIFY(sideA != nullptr);
    QVERIFY(sideB != nullptr);
    lanrdp::Session a(sideA), b(sideB);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(30);
    streamer.setH264Params(30, 8 * 1000 * 1000, 2);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    // a：500 KB 介于高水位（≈333 KB）与逐目标上限（750 KB）之间 ⇒ 仍在参与调节
    streamer.setPendingSourceFor(&a, []() { return qint64(500 * 1024); });
    streamer.setPendingSourceFor(&b, []() { return qint64(0); });
    streamer.addTarget(&a);
    streamer.addTarget(&b);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(streamer.adaptiveBitrate() < 8 * 1000 * 1000, 5000);
    streamer.stop();
}

// ---------------------------------------------------------------------------
// 背压阈值必须按编码方式分口径
//
// 病灶：`kMaxPendingBytes = 8 MB` 是照 4K **裸帧**（一帧 33 MB）定的。
// 同一份 H.264 在 12 Mbps 下每帧只有 75 KB ⇒ 8 MB 等于五秒多的陈旧画面，
// 触发时对端早已落后五秒，「降质但跟手」变成「越拖越旧」。
// ---------------------------------------------------------------------------
void TestStreamer::pendingLimitTracksCodecAndBitrate()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(20);

    // 编码器还没建 ⇒ 实际是裸帧路径 ⇒ 只能按裸帧口径（小于一帧）
    QCOMPARE(streamer.pendingLimitBytes(), qint64(8 * 1024 * 1024));

    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);
    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);

    // 12 Mbps = 1.5 MB/s × 0.75 s = 1.125 MB
    QCOMPARE(streamer.pendingLimitBytes(), qint64(12 * 1000 * 1000 / 8 * 3 / 4));

    // 换成 4 Mbps：上限必须跟着降 —— 写死字节数会让低码率下的容忍时长大三倍
    streamer.setH264Params(20, 4 * 1000 * 1000, 2);
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    QCOMPARE(streamer.pendingLimitBytes(), qint64(4 * 1000 * 1000 / 8 * 3 / 4));

    streamer.stop();
}

// ---------------------------------------------------------------------------
// H.264 下跳帧会断参考链：恢复必须从关键帧重新起步
//
// 病灶：`sendH264Units` 只是「本帧不发给这个目标」，不记任何状态。积压降下来
// 之后放行的第一个 P 帧引用着它没收到的帧 ⇒ 解码端要么解失败丢帧、要么花屏到
// 下一个自然关键帧（GOP 2 s）。而慢端一震荡就会反复断。
// ---------------------------------------------------------------------------
void TestStreamer::congestedH264TargetResyncsThroughKeyframe()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(320, 240); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(20);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    // GOP 拉到 10 秒：恢复时必须**靠自己请求**的 IDR，等不到自然关键帧。
    // （用默认 2 秒会掩盖病灶 —— 只要把等待超时设得比 GOP 长，坏实现也能通过。）
    streamer.setH264Params(20, 12 * 1000 * 1000, 10);
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.framesSent() >= 3, 5000);
    QTest::qWait(100);  // 让「跳帧之前」那批字节到齐，mark 才能落在一个干净的边界上

    // 前置条件：编码器确实在出 P 帧。否则「恢复后第一帧是不是关键帧」根本无从谈起
    //（若未来编码器在小画面上每帧都出 IDR，这条用例会静悄悄地失去意义）。
    {
        QByteArray    probe  = received;
        qsizetype     used   = 0;
        lanrdp::Frame probed;
        int           nonKey = 0;
        while (lanrdp::Frame::tryParse(probe, &probed, &used) == lanrdp::ParseStatus::Ok) {
            if (probed.type == static_cast<quint8>(lanrdp::FrameType::ScreenFrameH264)) {
                if (const auto h264 = lanrdp::decodeH264Frame(probed.payload); h264 && !h264->keyframe)
                    ++nonKey;
            }
            probe.remove(0, used);
            used = 0;
        }
        QVERIFY2(nonKey >= 1, "编码器没有产出 P 帧，本用例的前提不成立");
    }

    // 积压远超上限（12 Mbps 上限 1.125 MB）：该目标被跳过并进入「等关键帧」
    streamer.setPendingSource([]() { return qint64(64 * 1024 * 1024); });
    QTRY_VERIFY_WITH_TIMEOUT(streamer.targetAwaitsKeyframe(&session), 1000);

    const qsizetype mark = received.size();

    // 积压恢复：必须靠**新的 IDR** 才能继续，而不是把队列里的 P 帧放行。
    // 超时 1.5 秒 —— 远小于 10 秒 GOP，所以「等自然关键帧」这条路走不通。
    streamer.setPendingSource([]() { return qint64(0); });
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.targetAwaitsKeyframe(&session), 1500);
    QTest::qWait(100);
    streamer.stop();

    QVERIFY2(streamer.keyframeRequestCount() >= 1,
             "恢复必须主动请求关键帧 —— GOP 2 s 内等不到自然关键帧");

    // 逐帧看恢复之后的流量：第一个 H.264 帧必须是关键帧
    QByteArray  tail     = received.mid(mark);
    qsizetype   consumed = 0;
    lanrdp::Frame frame;
    bool        sawH264  = false;
    bool        isKey    = false;
    while (lanrdp::Frame::tryParse(tail, &frame, &consumed) == lanrdp::ParseStatus::Ok) {
        if (frame.type == static_cast<quint8>(lanrdp::FrameType::ScreenFrameH264)) {
            if (const auto h264 = lanrdp::decodeH264Frame(frame.payload)) {
                sawH264 = true;
                isKey   = h264->keyframe;
            }
            break;
        }
        tail.remove(0, consumed);
        consumed = 0;
    }
    QVERIFY2(sawH264, "积压恢复后应当继续收到 H.264 帧");
    QVERIFY2(isKey, "恢复后的第一帧必须是关键帧，否则对端要花屏到下一个 GOP");
}

// ---------------------------------------------------------------------------
// H.264 编码失败后的降级
//
// 病灶：`encodeH264` 失败时 `onTick` 不 return，同一 tick 直落裸帧路径；下一 tick
// 又回到 H.264 再试 ⇒ **帧类型逐帧抖动**，而 `codec()` 一直宣称 H.264（对外撒谎）。
// 修法：首次失败即**显式** `codec_ = RawFrames` + 发一次 `codecFallback`，此后不再试。
// 用**奇数尺寸**做确定性触发：`encodeH264` 在创建编码器之前就因 NV12 不支持而失败，
// 无需真实 Media Foundation 环境。
// ---------------------------------------------------------------------------

// 首次失败 ⇒ 切到裸帧，且不再产生 H.264 帧（帧类型稳定）。
void TestStreamer::h264FailureSwitchesToRawAndStopsRetrying()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    // 奇数尺寸 ⇒ H.264 编码必然失败（NV12 不支持）。
    streamer.setSource([](QImage *out) { *out = makeImage(63, 49); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(20);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);

    streamer.start();
    // 一帧裸帧（63*49*4 + 头）就足够证明「已在发裸帧」。
    const int rawFrameSize = lanrdp::kRawFrameHeaderSize + 63 * 49 * 4;
    QTRY_VERIFY_WITH_TIMEOUT(received.size() >= rawFrameSize, 5000);
    streamer.stop();

    QCOMPARE(streamer.effectiveCodec(), lanrdp::StreamCodec::RawFrames);
    QVERIFY2(!streamer.h264Active(), "降级后不该还宣称 H.264 生效");

    // 收到的帧**全是**裸帧，没有 H.264 帧混进来。
    qsizetype     consumed = 0;
    int           raw      = 0;
    int           h264     = 0;
    lanrdp::Frame frame;
    while (lanrdp::Frame::tryParse(received, &frame, &consumed) == lanrdp::ParseStatus::Ok) {
        if (frame.type == static_cast<quint8>(lanrdp::FrameType::ScreenFrameRaw))
            ++raw;
        else if (frame.type == static_cast<quint8>(lanrdp::FrameType::ScreenFrameH264))
            ++h264;
        received.remove(0, consumed);
        consumed = 0;
    }
    QVERIFY2(raw >= 1, "应当发裸帧");
    QCOMPARE(h264, 0);
}

// codecFallback 只发一次（多 tick 后仍是 1）—— 不能每帧都报。
void TestStreamer::codecFallbackIsEmittedExactlyOnce()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    int fallbackCount = 0;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) { *out = makeImage(63, 49); return lanrdp::CaptureStatus::Ok; });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    QObject::connect(&streamer, &lanrdp::ScreenStreamer::codecFallback,
                     [&fallbackCount](const QString &) { ++fallbackCount; });
    streamer.addTarget(&session);

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(fallbackCount >= 1, 5000);
    QTest::qWait(200);  // 再给几十个 tick 的机会，确认不会重复报
    streamer.stop();

    QCOMPARE(fallbackCount, 1);
}

// 降级后用户再次选 H.264 ⇒ 必须允许重新尝试（不能永久锁死在裸帧）。
void TestStreamer::reselectingH264AfterFallbackRetries()
{
    QTcpServer server;
    QTcpSocket client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    bool oddSize = true;

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&oddSize](QImage *out) {
        *out = oddSize ? makeImage(63, 49) : makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(20);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);

    streamer.start();
    QTRY_COMPARE_WITH_TIMEOUT(streamer.effectiveCodec(), lanrdp::StreamCodec::RawFrames, 5000);

    // 修好尺寸 + 重新勾选 H.264 ⇒ 应当可以重新尝试（h264Active 变真）。
    oddSize = false;
    streamer.setCodec(lanrdp::StreamCodec::RawFrames);   // 先显式回裸帧（模拟用户取消勾选）
    streamer.setCodec(lanrdp::StreamCodec::H264);        // 再勾上
    QTRY_VERIFY_WITH_TIMEOUT(streamer.h264Active(), 5000);
    streamer.stop();
}

// ---- 多屏：换输出 ----

// 换屏必须让**下一帧**成为关键帧。
//
// 为什么不能只靠「分辨率变了编码器会重建」：两块屏分辨率相同时编码器根本不重建，
// 换屏后的第一帧是 P 帧 ⇒ 控制端花屏到下一个自然 IDR（默认 GOP 2 s）。
void TestStreamer::switchingOutputRequestsKeyframe()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);
    streamer.start();

    // 先跑进稳态：编码器热身完毕，开局那次「新观看者必须 IDR」已被消费掉。
    QTRY_VERIFY_WITH_TIMEOUT(!received.isEmpty(), 5000);
    if (!streamer.h264Active())
        QSKIP("本机没有可用的 H.264 编码器，跳过");
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.keyframeRequested(), 10000);

    streamer.setOutputIndex(1);
    QVERIFY2(streamer.keyframeRequested(),
             "换屏后必须重新出 IDR，否则控制端要花屏到下一个自然关键帧");
    QCOMPARE(streamer.outputIndex(), 1);

    streamer.stop();
}

// 切到**已经选中的**那块屏不该再重建抓屏器（用户连点两下不该反复抖）。
void TestStreamer::switchingToSameOutputIsNoop()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(!received.isEmpty(), 5000);
    if (!streamer.h264Active())
        QSKIP("本机没有可用的 H.264 编码器，跳过");

    streamer.setOutputIndex(0);
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.keyframeRequested(), 10000);
    streamer.setOutputIndex(0);   // 同一个值
    QVERIFY2(!streamer.keyframeRequested(), "选中的还是同一块屏，不该再强制一次 IDR");

    streamer.stop();
}

// requestKeyframe() 是「一次性」的：下一帧编出来之后必须自动清掉，
// 否则每一帧都是 IDR，码率会炸。
void TestStreamer::requestKeyframeIsConsumedByNextFrame()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(!received.isEmpty(), 5000);
    if (!streamer.h264Active())
        QSKIP("本机没有可用的 H.264 编码器，跳过");
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.keyframeRequested(), 10000);

    streamer.requestKeyframe();
    QVERIFY(streamer.keyframeRequested());
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.keyframeRequested(), 5000);

    streamer.stop();
}

// 换屏不能把流打断：裸帧路径下换完之后必须继续有帧到达
// （抓屏器被作废，下个 tick 要能自己重建回来）。
void TestStreamer::switchingOutputKeepsFramesFlowing()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::RawFrames);
    streamer.addTarget(&session);
    streamer.start();

    const int frameBytes = lanrdp::kRawFrameHeaderSize + 64 * 48 * 4;
    QTRY_VERIFY_WITH_TIMEOUT(received.size() >= frameBytes, 5000);

    const qsizetype before = received.size();
    streamer.setOutputIndex(1);
    QTRY_VERIFY_WITH_TIMEOUT(received.size() >= before + 2 * frameBytes, 5000);
    QVERIFY(streamer.isRunning());

    streamer.stop();
}

// 隐私遮挡的推流侧。两件事各守一条：
// · 暂停期间**连抓屏都不做**（不是「抓了但不发」）—— 否则暂停的这段时间会
//   悄悄积累一堆没人要的帧；
// · 恢复时**必须**强制 IDR。不这么做控制端要花屏到下一个自然关键帧，
//   而遮挡解除的那一刻正是机主最希望对方立刻看清的时刻。
void TestStreamer::pauseStopsFramesAndResumeForcesKeyframe()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    int captures = 0;
    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&captures](QImage *out) {
        ++captures;
        *out = makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);
    streamer.start();

    // 先跑进稳态：开局那次「新观看者必须 IDR」得先被消费掉，
    // 之后 keyframeRequested() 才能当作「恢复时有没有强制 IDR」的判据。
    QTRY_VERIFY_WITH_TIMEOUT(!received.isEmpty(), 5000);
    if (!streamer.h264Active())
        QSKIP("本机没有可用的 H.264 编码器，跳过");
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.keyframeRequested(), 10000);

    QVERIFY(!streamer.isPaused());

    streamer.setPaused(true);
    QVERIFY(streamer.isPaused());

    QTest::qWait(80);   // 让已经在路上的那一个 tick 走完
    const int     capturesAtPause = captures;
    const quint64 framesAtPause   = streamer.framesSent();

    QTest::qWait(200);
    QCOMPARE(captures, capturesAtPause);            // 暂停期间不抓屏
    QCOMPARE(streamer.framesSent(), framesAtPause); // 更不发帧

    streamer.setPaused(false);
    QVERIFY2(streamer.keyframeRequested(),
             "恢复后必须强制 IDR，否则控制端要花屏到下一个自然关键帧");
    QTRY_VERIFY_WITH_TIMEOUT(streamer.framesSent() > framesAtPause, 5000);

    streamer.stop();
}

// v11 隐私遮挡：进入遮挡时控制端必须立刻看到黑屏，而不是停在最后一帧。
// 契约：
//   · setCurtain(true) 后**恰好**发一帧关键帧，内容是纯黑（Y=16 / UV=128 合成）；
//   · 之后生产者停拍：不再抓屏、不再出任何帧（暂停前余帧也不许漏出）；
//   · 解除时重建编码器：下一帧必为 IDR。
void TestStreamer::curtainSendsSingleBlackKeyframeThenStops()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    int captures = 0;
    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&captures](QImage *out) {
        ++captures;
        *out = makeImage(64, 48);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.setCodec(lanrdp::StreamCodec::H264);
    streamer.addTarget(&session);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(!received.isEmpty(), 5000);
    if (!streamer.h264Active())
        QSKIP("本机没有可用的 H.264 编码器，跳过");
    QTRY_VERIFY_WITH_TIMEOUT(!streamer.keyframeRequested(), 10000);

    const int framesBefore = collectH264Frames(received).size();

    streamer.setCurtain(true);
    QVERIFY(streamer.isCurtained());
    QVERIFY(streamer.isPaused());

    // setCurtain 之前已经在路上的真实帧允许先到（状态帧会先让控制端盖黑遮罩），
    // 但必须等到一帧「关键帧 + 纯黑」的黑帧；等到它之后不再许有任何帧。
    auto lastFrameIsBlackKeyframe = [&received]() {
        const QVector<lanrdp::H264Frame> frames = collectH264Frames(received);
        if (frames.isEmpty() || !frames.last().keyframe)
            return false;
        lanrdp::H264Decoder decoder;
        if (!decoder.open(int(frames.last().width), int(frames.last().height)))
            return false;
        QVector<QImage> images;
        if (!decoder.decodeFrame(frames.last().bitstream, images) && images.isEmpty())
            return false;
        if (images.isEmpty())
            decoder.flush(images);
        if (images.isEmpty())
            return false;
        const QImage img = images.last();
        const QPoint samples[] = { QPoint(0, 0), QPoint(img.width() / 2, img.height() / 2),
                                   QPoint(img.width() - 1, img.height() - 1) };
        for (const QPoint &pt : samples) {
            const QColor c = img.pixelColor(pt);
            if (!(c.red() < 40 && c.green() < 40 && c.blue() < 40))
                return false;
        }
        return true;
    };
    QTRY_VERIFY_WITH_TIMEOUT(lastFrameIsBlackKeyframe(), 5000);
    QTest::qWait(150);   // 留出时间看「多余帧」是否漏出

    const QVector<lanrdp::H264Frame> frames = collectH264Frames(received);
    QVERIFY2(frames.size() > framesBefore, "进入遮挡必须送出一帧黑画面");
    QVERIFY2(lastFrameIsBlackKeyframe(), "黑帧之后又漏出了真实画面帧");
    const lanrdp::H264Frame &curtainFrame = frames.last();
    QVERIFY2(curtainFrame.keyframe, "遮挡黑帧必须是关键帧，控制端才能脱离旧参考帧");
    QCOMPARE(curtainFrame.width, 64u);
    QCOMPARE(curtainFrame.height, 48u);

    // 遮挡期间：不抓屏、不再发任何帧
    const int capturesAtCurtain = captures;
    const int framesAtCurtain   = frames.size();
    QTest::qWait(150);
    QCOMPARE(captures, capturesAtCurtain);
    QCOMPARE(collectH264Frames(received).size(), framesAtCurtain);

    // 解除遮挡：恢复抓屏，且下一帧是 IDR
    streamer.setCurtain(false);
    QVERIFY(!streamer.isCurtained());
    QVERIFY(!streamer.isPaused());
    QVERIFY2(streamer.keyframeRequested(), "解除遮挡后必须强制 IDR");

    QTRY_VERIFY_WITH_TIMEOUT(collectH264Frames(received).size() > framesAtCurtain, 5000);
    const QVector<lanrdp::H264Frame> resumed = collectH264Frames(received);
    QVERIFY(resumed.size() > framesAtCurtain);
    QVERIFY2(resumed.at(framesAtCurtain).keyframe, "解除遮挡后的第一帧必须是关键帧");

    streamer.stop();
}

void TestStreamer::cursorStateBroadcastOnlyWhenChanged()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::CursorSnapshot snap;
    snap.valid        = true;
    snap.visible      = true;
    snap.nx           = 1000;
    snap.ny           = 2000;
    snap.shapeRev     = 1;
    snap.shape.width  = 2;
    snap.shape.height = 2;
    snap.shape.normW  = 1000;
    snap.shape.normH  = 2000;
    snap.shape.pixels = QByteArray(2 * 2 * 4, char(0x40));

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(32, 24);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setCursorSource([&snap](lanrdp::CursorSnapshot *out) {
        *out = snap;
        return true;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&session);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(received).pos >= 1
                                 && tallyCursorFrames(received).shape >= 1, 5000);
    // 状态没变时后续各拍不得重复发（像素数据 KiB 级，每拍重发白烧带宽）
    QTest::qWait(80);
    CursorTally t = tallyCursorFrames(received);
    QCOMPARE(t.bad, 0);
    QCOMPARE(t.pos, 1);
    QCOMPARE(t.shape, 1);
    QCOMPARE(t.lastVisible, true);
    QCOMPARE(t.lastNx, quint16(1000));
    QCOMPARE(t.lastNy, quint16(2000));
    QCOMPARE(t.lastNormW, quint16(1000));
    QCOMPARE(t.lastNormH, quint16(2000));

    // 位置变化触发一帧新的 CURSOR_POS；形状版本变化触发一帧新的 CURSOR_SHAPE
    snap.nx           = 3000;
    snap.ny           = 4000;
    snap.shapeRev     = 2;
    snap.shape.normW  = 1500;
    snap.shape.normH  = 2500;
    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(received).pos >= 2
                                 && tallyCursorFrames(received).shape >= 2, 5000);
    QTest::qWait(60);
    t = tallyCursorFrames(received);
    QCOMPARE(t.pos, 2);
    QCOMPARE(t.shape, 2);
    QCOMPARE(t.lastNx, quint16(3000));
    QCOMPARE(t.lastNy, quint16(4000));
    QCOMPARE(t.lastNormW, quint16(1500));
    QCOMPARE(t.lastNormH, quint16(2500));

    streamer.stop();
}

void TestStreamer::pauseHidesCursorAndResumeResends()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QByteArray received;
    QObject::connect(&client, &QTcpSocket::readyRead,
                     [&received, &client]() { received.append(client.readAll()); });

    lanrdp::CursorSnapshot snap;
    snap.valid        = true;
    snap.visible      = true;
    snap.nx           = 500;
    snap.ny           = 600;
    snap.shapeRev     = 1;
    snap.shape.width  = 2;
    snap.shape.height = 2;
    snap.shape.normW  = 1000;
    snap.shape.normH  = 1000;
    snap.shape.pixels = QByteArray(2 * 2 * 4, char(0x20));

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(32, 24);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setCursorSource([&snap](lanrdp::CursorSnapshot *out) {
        *out = snap;
        return true;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&session);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(received).pos >= 1, 5000);

    // 遮挡暂停：立即发一帧「不可见」收起对端光标，暂停期间不再抓也不发
    const int mark = int(received.size());
    streamer.setPaused(true);
    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(received.mid(mark)).pos >= 1, 3000);
    CursorTally t = tallyCursorFrames(received.mid(mark));
    QCOMPARE(t.bad, 0);
    QCOMPARE(t.pos, 1);
    QCOMPARE(t.shape, 0);
    QCOMPARE(t.lastVisible, false);
    QTest::qWait(80);
    t = tallyCursorFrames(received.mid(mark));
    QCOMPARE(t.pos, 1);
    QCOMPARE(t.shape, 0);

    // 恢复后重新补发当前形状 + 位置（重置后已广播状态不再作数）
    const int resumeMark = int(received.size());
    streamer.setPaused(false);
    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(received.mid(resumeMark)).pos >= 1
                                 && tallyCursorFrames(received.mid(resumeMark)).shape >= 1,
                             5000);
    t = tallyCursorFrames(received.mid(resumeMark));
    QCOMPARE(t.bad, 0);
    QVERIFY(t.lastVisible);
    QCOMPARE(t.lastNx, quint16(500));
    QCOMPARE(t.lastNy, quint16(600));
    QCOMPARE(t.lastNormW, quint16(1000));

    streamer.stop();
}

void TestStreamer::newTargetGetsCurrentCursorState()
{
    QTcpServer  serverA;
    QTcpSocket  clientA;
    QTcpSocket *serverSideA = makeLoopbackServerSide(&serverA, &clientA);
    QTcpServer  serverB;
    QTcpSocket  clientB;
    QTcpSocket *serverSideB = makeLoopbackServerSide(&serverB, &clientB);
    QVERIFY(serverSideA != nullptr);
    QVERIFY(serverSideB != nullptr);

    lanrdp::Session sessionA(serverSideA);
    lanrdp::Session sessionB(serverSideB);

    QByteArray receivedA;
    QByteArray receivedB;
    QObject::connect(&clientA, &QTcpSocket::readyRead,
                     [&receivedA, &clientA]() { receivedA.append(clientA.readAll()); });
    QObject::connect(&clientB, &QTcpSocket::readyRead,
                     [&receivedB, &clientB]() { receivedB.append(clientB.readAll()); });

    lanrdp::CursorSnapshot snap;
    snap.valid        = true;
    snap.visible      = true;
    snap.nx           = 700;
    snap.ny           = 800;
    snap.shapeRev     = 1;
    snap.shape.width  = 2;
    snap.shape.height = 2;
    snap.shape.normW  = 1200;
    snap.shape.normH  = 1300;
    snap.shape.pixels = QByteArray(2 * 2 * 4, char(0x30));

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(32, 24);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setCursorSource([&snap](lanrdp::CursorSnapshot *out) {
        *out = snap;
        return true;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&sessionA);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(receivedA).pos >= 1
                                 && tallyCursorFrames(receivedA).shape >= 1, 5000);

    // 桌面静止 + 指针不动时新观众也要立刻看到当前光标（补发缓存形状 + 位置）
    streamer.addTarget(&sessionB);
    QTRY_VERIFY_WITH_TIMEOUT(tallyCursorFrames(receivedB).pos >= 1
                                 && tallyCursorFrames(receivedB).shape >= 1, 5000);
    const CursorTally t = tallyCursorFrames(receivedB);
    QCOMPARE(t.bad, 0);
    QVERIFY(t.lastVisible);
    QCOMPARE(t.lastNx, quint16(700));
    QCOMPARE(t.lastNy, quint16(800));
    QCOMPARE(t.lastNormW, quint16(1200));
    QCOMPARE(t.lastNormH, quint16(1300));
    // 老观众不该因为新观众接入又收到一遍
    QCOMPARE(tallyCursorFrames(receivedA).pos, 1);
    QCOMPARE(tallyCursorFrames(receivedA).shape, 1);

    streamer.stop();
}

// ---------------------------------------------------------------------------
// P33：拆两条线程（采集+编码 / socket+注入）
// ---------------------------------------------------------------------------

void TestStreamer::frameQueueIsBoundedAndDropsOldest()
{
    lanrdp::StreamFrameQueue one;   // 默认容量 1 帧
    QCOMPARE(one.capacity(), 1);
    QCOMPARE(one.size(), 0);

    lanrdp::StreamPacket a;
    a.width = 1;
    lanrdp::StreamPacket b;
    b.width = 2;
    QVERIFY(!one.push(std::move(a)));   // 空队列不丢帧
    QCOMPARE(one.size(), 1);
    QVERIFY(one.push(std::move(b)));    // 满：丢最旧（a）并返回 true
    QCOMPARE(one.size(), 1);
    QCOMPARE(one.droppedCount(), quint64(1));

    lanrdp::StreamPacket out;
    QVERIFY(one.pop(&out));
    QCOMPARE(out.width, 2);             // 留下的是最新的帧
    QVERIFY(!one.pop(&out));
    QCOMPARE(one.size(), 0);

    // 容量 2：按 FIFO 丢最旧
    lanrdp::StreamFrameQueue two(2);
    lanrdp::StreamPacket p1; p1.width = 11;
    lanrdp::StreamPacket p2; p2.width = 22;
    lanrdp::StreamPacket p3; p3.width = 33;
    QVERIFY(!two.push(std::move(p1)));
    QVERIFY(!two.push(std::move(p2)));
    QCOMPARE(two.size(), 2);
    QVERIFY(two.push(std::move(p3)));
    QCOMPARE(two.droppedCount(), quint64(1));
    QVERIFY(two.pop(&out));
    QCOMPARE(out.width, 22);
    QVERIFY(two.pop(&out));
    QCOMPARE(out.width, 33);
    two.clear();
    QCOMPARE(two.size(), 0);
}

void TestStreamer::captureRunsOnProducerThread()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    std::atomic<QThread *> sourceThread{nullptr};

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&sourceThread](QImage *out) {
        sourceThread.store(QThread::currentThread());
        *out = makeImage(16, 16);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&session);
    streamer.start();

    QTRY_VERIFY_WITH_TIMEOUT(sourceThread.load() != nullptr, 5000);
    QVERIFY2(sourceThread.load() != QThread::currentThread(),
             "抓屏/编码必须离开宿主线程，跑在独立的生产者线程");
    streamer.stop();
}

void TestStreamer::slowCaptureDoesNotBlockHostThread()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    std::atomic<int> captures{0};

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([&captures](QImage *out) {
        captures.fetch_add(1);
        QThread::msleep(70);   // 模拟慢抓屏/慢编码占住生产者线程
        *out = makeImage(16, 16);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&session);

    int          hostTicks = 0;
    QTimer       ticker;
    ticker.setInterval(5);
    QObject::connect(&ticker, &QTimer::timeout, [&hostTicks]() { ++hostTicks; });
    ticker.start();

    streamer.start();
    QTest::qWait(400);
    ticker.stop();
    streamer.stop();

    QVERIFY2(captures.load() >= 1, "慢抓屏期间也应产出帧");
    // 旧实现（抓屏与 socket/注入同线程）这 400 ms 里宿主定时器被 70 ms 的抓屏反复堵住；
    // 拆线程后宿主线程应持续可调度（400 ms / 5 ms ≈ 80 次，放宽到 25）。
    QVERIFY2(hostTicks >= 25,
             qPrintable(QStringLiteral("宿主线程被慢抓屏堵住了：400 ms 只触发了 %1 次 5 ms 定时器")
                            .arg(hostTicks)));
}

void TestStreamer::destructorStopsProducerBounded()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    QElapsedTimer elapsed;
    {
        lanrdp::ScreenStreamer streamer;
        streamer.setSource([](QImage *out) {
            QThread::msleep(120);
            *out = makeImage(16, 16);
            return lanrdp::CaptureStatus::Ok;
        });
        streamer.setIntervalMs(10);
        streamer.addTarget(&session);
        streamer.start();
        QTest::qWait(40);   // 让生产者进入一次 120 ms 的抓屏
        elapsed.start();
    }
    QVERIFY2(elapsed.elapsed() < 3000,
             qPrintable(QStringLiteral("析构等待生产者收尾过久：%1 ms").arg(elapsed.elapsed())));
}

void TestStreamer::stopStopsProductionAndRestartResumes()
{
    QTcpServer  server;
    QTcpSocket  client;
    QTcpSocket *serverSide = makeLoopbackServerSide(&server, &client);
    QVERIFY(serverSide != nullptr);
    lanrdp::Session session(serverSide);

    lanrdp::ScreenStreamer streamer;
    streamer.setSource([](QImage *out) {
        *out = makeImage(32, 24);
        return lanrdp::CaptureStatus::Ok;
    });
    streamer.setIntervalMs(10);
    streamer.addTarget(&session);
    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.framesSent() >= 1, 5000);

    streamer.stop();
    QVERIFY(!streamer.isRunning());
    const quint64 stoppedAt = streamer.framesSent();
    QTest::qWait(80);
    QCOMPARE(streamer.framesSent(), stoppedAt);   // 停掉后不再产帧/送帧

    streamer.start();
    QTRY_VERIFY_WITH_TIMEOUT(streamer.framesSent() > stoppedAt, 5000);
    streamer.stop();
}

QTEST_GUILESS_MAIN(TestStreamer)
#include "test_streamer.moc"
