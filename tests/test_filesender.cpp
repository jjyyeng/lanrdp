#include <QtTest/QtTest>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QVector>

#include <memory>
#include <functional>

#include "net/FileSender.h"
#include "net/Session.h"
#include "protocol/FileTransfer.h"
#include "protocol/Frame.h"

// FileSender —— 读文件、分块、流式 sha256、背压
class TestFileSender : public QObject
{
    Q_OBJECT

private slots:
    void reportsUnreadableFile();
    void rejectsEmptyFile();
    void streamsFileInOrderedChunks();
    void sendsTwoTransfersInSequence();
    void abortMarksTransferFailed();
    // 源文件在传输中途被截断/读取出错
    void reportsTruncatedFileMidTransfer();

    // F-8：限速真的按速率节流；取消时发 FILE_CANCEL 且不发 FILE_END
    void rateLimitPacesTransfer();
    void cancelSendsFileCancelFrame();

    // v11：FILE_RESULT 回执状态机
    void waitsForResultBeforeFinishing();
    void resultFailureCarriesPeerReason();
    void resultTimeoutFails();
    void ignoresMismatchedResult();
    void earlyFailureDuringSendingStopsTransfer();
    void cancelWhileAwaitingResultSendsNoCancelFrame();
    void disconnectWhileAwaitingResultFails();
};

namespace {

QByteArray makeContent(int size)
{
    QByteArray data;
    data.resize(size);
    quint32 state = 0x9E3779B9u;
    for (int i = 0; i < size; ++i) {
        state = state * 1664525u + 1013904223u;
        data[i] = static_cast<char>((state >> 13) & 0xFF);
    }
    return data;
}

QString writeTempFile(const QTemporaryDir &dir, const QString &name, const QByteArray &content)
{
    const QString path = QDir(dir.path()).absoluteFilePath(name);
    QFile         file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.write(content);
    file.close();
    return path;
}

// loopback 上的一对 Session：指定哪一侧当发送方，另一侧收集帧。
// 默认扮演「正常接收端」：收到 FILE_END 就回一条成功的 FILE_RESULT。
struct Wire
{
    QTcpServer                      server;
    std::unique_ptr<lanrdp::Session> senderSide;
    std::unique_ptr<lanrdp::Session> peerSide;
    QVector<lanrdp::Frame>           frames;

    bool    autoAck       = true;
    bool    autoAckOk     = true;
    QString autoAckReason;
    std::function<void(const lanrdp::FileResult &)> resultSink;
};

bool setupWire(Wire *wire)
{
    if (!wire->server.listen(QHostAddress::LocalHost, 0))
        return false;

    auto *clientSocket = new QTcpSocket();
    clientSocket->connectToHost(QHostAddress::LocalHost, wire->server.serverPort());
    if (!clientSocket->waitForConnected(3000))
        return false;
    if (!wire->server.waitForNewConnection(3000))
        return false;

    QTcpSocket *serverSide = wire->server.nextPendingConnection();
    if (!serverSide)
        return false;

    // Session 接管 socket 所有权（setParent），因此两端都用堆对象
    wire->senderSide = std::make_unique<lanrdp::Session>(clientSocket);
    wire->peerSide   = std::make_unique<lanrdp::Session>(serverSide);

    QObject::connect(wire->peerSide.get(), &lanrdp::Session::frameReceived,
                     wire->peerSide.get(),
                     [wire](const lanrdp::Frame &frame) {
                         wire->frames.append(frame);
                         if (!wire->autoAck
                             || frame.type != static_cast<quint8>(lanrdp::FrameType::FileEnd))
                             return;
                         const auto end = lanrdp::decodeFileEnd(frame.payload);
                         if (!end.has_value())
                             return;
                         lanrdp::FileResult result;
                         result.transferId = end->transferId;
                         result.ok         = wire->autoAckOk;
                         result.reason     = wire->autoAckReason;
                         wire->peerSide->sendFrame(
                             static_cast<quint8>(lanrdp::FrameType::FileResult),
                             lanrdp::encodeFileResult(result));
                     });

    QObject::connect(wire->senderSide.get(), &lanrdp::Session::frameReceived,
                     wire->senderSide.get(),
                     [wire](const lanrdp::Frame &frame) {
                         if (frame.type != static_cast<quint8>(lanrdp::FrameType::FileResult))
                             return;
                         const auto result = lanrdp::decodeFileResult(frame.payload);
                         if (result.has_value() && wire->resultSink)
                             wire->resultSink(*result);
                     });
    return true;
}

struct RunResult
{
    int     count = 0;
    bool    ok    = false;
    QString path;
    QString message;
};

void watch(lanrdp::FileSender *sender, RunResult *result)
{
    QObject::connect(sender, &lanrdp::FileSender::finished, sender,
                     [result](bool ok, const QString &path, const QString &message) {
                         ++result->count;
                         result->ok      = ok;
                         result->path    = path;
                         result->message = message;
                     });
}

void sendResult(lanrdp::Session *peer, quint32 transferId, bool ok, const QString &reason = {})
{
    lanrdp::FileResult result;
    result.transferId = transferId;
    result.ok         = ok;
    result.reason     = reason;
    peer->sendFrame(static_cast<quint8>(lanrdp::FrameType::FileResult),
                    lanrdp::encodeFileResult(result));
}

} // namespace

void TestFileSender::reportsUnreadableFile()
{
    lanrdp::FileSender sender(nullptr);
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(!sender.start(QDir::temp().absoluteFilePath(QStringLiteral("lanrdp-no-such-file.bin")), 1));
    QCOMPARE(result.count, 1);
    QVERIFY(!result.ok);
    QVERIFY(!result.message.isEmpty());
}

void TestFileSender::rejectsEmptyFile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("empty.bin"), QByteArray());
    QVERIFY(!path.isEmpty());

    lanrdp::FileSender sender(nullptr);
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(!sender.start(path, 2));
    QCOMPARE(result.count, 1);
    QVERIFY(!result.ok);
}

void TestFileSender::streamsFileInOrderedChunks()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 跨 3 块，最后一块不满
    const QByteArray content = makeContent(lanrdp::kFileChunkSize * 2 + 777);
    const QString    path    = writeTempFile(dir, QStringLiteral("payload.bin"), content);
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 11));
    QCOMPARE(sender.fileName(), QStringLiteral("payload.bin"));
    QCOMPARE(sender.totalBytes(), quint64(content.size()));

    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 5000);
    QVERIFY2(result.ok, qPrintable(result.message));
    QCOMPARE(result.path, path);

    // 等对端把帧收齐：HEADER + 3 CHUNK + END
    QTRY_COMPARE_WITH_TIMEOUT(wire.frames.size(), 5, 5000);

    // 首帧 HEADER
    const auto header = lanrdp::decodeFileHeader(wire.frames.at(0).payload);
    QVERIFY(header.has_value());
    QVERIFY(wire.frames.at(0).type == static_cast<quint8>(lanrdp::FrameType::FileHeader));
    QCOMPARE(header->transferId, 11u);
    QCOMPARE(header->name, QStringLiteral("payload.bin"));
    QCOMPARE(header->totalSize, quint64(content.size()));

    // 中间是 CHUNK，偏移必须严格连续
    QByteArray reassembled;
    quint64    expectedOffset = 0;
    for (int i = 1; i <= 3; ++i) {
        QVERIFY(wire.frames.at(i).type == static_cast<quint8>(lanrdp::FrameType::FileChunk));
        const auto chunk = lanrdp::decodeFileChunk(wire.frames.at(i).payload);
        QVERIFY(chunk.has_value());
        QCOMPARE(chunk->transferId, 11u);
        QCOMPARE(chunk->offset, expectedOffset);
        QVERIFY(chunk->data.size() <= lanrdp::kFileChunkSize);
        reassembled.append(chunk->data);
        expectedOffset += quint64(chunk->data.size());
    }
    QCOMPARE(reassembled, content);

    // 末帧 END：字节数与 sha256 都要对
    QVERIFY(wire.frames.at(4).type == static_cast<quint8>(lanrdp::FrameType::FileEnd));
    const auto end = lanrdp::decodeFileEnd(wire.frames.at(4).payload);
    QVERIFY(end.has_value());
    QCOMPARE(end->transferId, 11u);
    QCOMPARE(end->bytesSent, quint64(content.size()));
    QCOMPARE(end->sha256, lanrdp::sha256Of(content));
    QCOMPARE(sender.sha256(), lanrdp::sha256Of(content));

    QVERIFY(!sender.busy());
}

void TestFileSender::sendsTwoTransfersInSequence()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QByteArray first  = makeContent(lanrdp::kFileChunkSize + 5);
    const QByteArray second = makeContent(4096);
    const QString    pathA  = writeTempFile(dir, QStringLiteral("a.bin"), first);
    const QString    pathB  = writeTempFile(dir, QStringLiteral("b.bin"), second);
    QVERIFY(!pathA.isEmpty() && !pathB.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(sender.start(pathA, 21));
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 5000);
    QVERIFY(result.ok);
    // 发送方可能在 start() 内同步就发完了，对端收齐是异步的，必须等
    QTRY_VERIFY_WITH_TIMEOUT(wire.frames.size() >= 3, 5000);
    const int afterFirst = wire.frames.size();

    QVERIFY(sender.start(pathB, 22));
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 2, 5000);
    QVERIFY(result.ok);

    QTRY_VERIFY_WITH_TIMEOUT(wire.frames.size() > afterFirst + 2, 5000);

    // 第二笔的 HEADER 必须带新的 transferId，且内容是第一笔之后的
    const auto headerB = lanrdp::decodeFileHeader(wire.frames.at(afterFirst).payload);
    QVERIFY(headerB.has_value());
    QCOMPARE(headerB->transferId, 22u);
    QCOMPARE(headerB->name, QStringLiteral("b.bin"));

    const auto endB = lanrdp::decodeFileEnd(wire.frames.last().payload);
    QVERIFY(endB.has_value());
    QCOMPARE(endB->transferId, 22u);
    QCOMPARE(endB->sha256, lanrdp::sha256Of(second));
}

void TestFileSender::abortMarksTransferFailed()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 必须大于单次 pump 预算（4 MiB），否则 start() 内就把整个文件发完了，
    // 也就没有「传输进行中」这个状态可中止
    const QByteArray content = makeContent(6 * 1024 * 1024 + 123);
    const QString    path    = writeTempFile(dir, QStringLiteral("c.bin"), content);
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 41));
    QVERIFY(sender.busy());

    sender.abort();

    QCOMPARE(result.count, 1);
    QVERIFY(!result.ok);
    QVERIFY(!sender.busy());
}

// `pump` 把「读到空」一律当成「文件读完」。
// 于是源文件在传输中途被改小 / 读取出错时，发送端会照常发出 FILE_END 并报
// 「发送完成」—— 而它实际只发了一半。接收端新加的 received_==totalSize_ 能兜住，
// 但那是**对方**在替我们发现；发送端自己必须先失败。
void TestFileSender::reportsTruncatedFileMidTransfer()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 必须大于单次 pump 预算（4 MiB），否则 start() 内就发完了，没有「传输中」可截断
    const QByteArray content = makeContent(6 * 1024 * 1024 + 321);
    const QString    path    = writeTempFile(dir, QStringLiteral("d.bin"), content);
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 61));
    QVERIFY(sender.busy());   // 确实还在传

    // 用第二个句柄把文件截断：模拟「源文件在传输中被改小」（另一进程改写 / 设备错误）。
    {
        QFile truncator(path);
        QVERIFY2(truncator.open(QIODevice::ReadWrite), "需要第二个句柄来模拟中途截断");
        QVERIFY(truncator.resize(0));
    }

    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 10000);
    QVERIFY2(!result.ok,
             "源文件在传输中变了就必须报失败，不能照常发 FILE_END 说「发送完成」");
    QVERIFY(!sender.busy());
}

// 限速：按字节速率节流，不是把文件发完就算。限速 512 KiB/s 发 3 块（192 KiB），
// 首块立即走，后面每块要等 64 KiB / 512 KiB/s = 125 ms。
void TestFileSender::rateLimitPacesTransfer()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QByteArray content = makeContent(lanrdp::kFileChunkSize * 3);
    const QString    path    = writeTempFile(dir, QStringLiteral("limited.bin"), content);
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    sender.setRateLimitBytesPerSecond(512 * 1024);
    QCOMPARE(sender.rateLimitBytesPerSecond(), quint64(512 * 1024));

    RunResult result;
    watch(&sender, &result);

    QElapsedTimer clock;
    clock.start();
    QVERIFY(sender.start(path, 71));
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 5000);
    const qint64 elapsed = clock.elapsed();
    QVERIFY2(result.ok, qPrintable(result.message));
    QCOMPARE(sender.sentBytes(), quint64(content.size()));
    QVERIFY2(elapsed >= 150, qPrintable(QStringLiteral("限速没生效：只用了 %1 ms").arg(elapsed)));
    QVERIFY2(elapsed < 4000, qPrintable(QStringLiteral("限速后耗时异常：%1 ms").arg(elapsed)));

    // 限速只改节奏，不改内容：帧序仍齐全
    QTRY_COMPARE_WITH_TIMEOUT(wire.frames.size(), 5, 5000);
    QByteArray reassembled;
    for (int i = 1; i <= 3; ++i)
        reassembled.append(lanrdp::decodeFileChunk(wire.frames.at(i).payload)->data);
    QCOMPARE(reassembled, content);
}

void TestFileSender::cancelSendsFileCancelFrame()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // 必须大于单次 pump 预算（4 MiB），cancel() 前一定还在传
    const QByteArray content = makeContent(6 * 1024 * 1024 + 123);
    const QString    path    = writeTempFile(dir, QStringLiteral("cancel.bin"), content);
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult          result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 81));
    QVERIFY(sender.busy());

    sender.cancel();
    QCOMPARE(result.count, 1);
    QVERIFY(!result.ok);
    QCOMPARE(result.message, QStringLiteral("已取消发送"));
    QVERIFY(!sender.busy());

    // 对端最终收到 FILE_CANCEL（排在已发出的块之后，TCP 有序），transferId 对得上
    QTRY_VERIFY_WITH_TIMEOUT(
        !wire.frames.isEmpty()
            && wire.frames.last().type == static_cast<quint8>(lanrdp::FrameType::FileCancel),
        5000);
    const auto id = lanrdp::decodeFileCancel(wire.frames.last().payload);
    QVERIFY(id.has_value());
    QCOMPARE(*id, 81u);

    // 取消不是「发送完成」：不能有 FILE_END
    for (const lanrdp::Frame &frame : wire.frames) {
        QVERIFY2(frame.type != static_cast<quint8>(lanrdp::FrameType::FileEnd),
                 "取消后不该再发 FILE_END");
    }
}

// v11：FILE_END 发完只代表「数据都排进缓冲了」，必须等对端 FILE_RESULT 才算完成。
void TestFileSender::waitsForResultBeforeFinishing()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("wait.bin"), makeContent(4096));
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 91));
    QTRY_VERIFY_WITH_TIMEOUT(
        !wire.frames.isEmpty()
            && wire.frames.last().type == static_cast<quint8>(lanrdp::FrameType::FileEnd),
        5000);

    // 对端还没回执：不能提前报完成
    QTest::qWait(100);
    QCOMPARE(result.count, 0);
    QVERIFY(sender.busy());

    sendResult(wire.peerSide.get(), 91, true);
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 5000);
    QVERIFY2(result.ok, qPrintable(result.message));
    QCOMPARE(result.message, QStringLiteral("对方已接收并校验通过"));
    QCOMPARE(result.path, path);
    QVERIFY(!sender.busy());
}

// 对端失败回执必须把原因带到发送端（真机：无法写入接收目录：拒绝访问）。
void TestFileSender::resultFailureCarriesPeerReason()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("fail.bin"), makeContent(2048));
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 92));
    QTRY_VERIFY_WITH_TIMEOUT(
        !wire.frames.isEmpty()
            && wire.frames.last().type == static_cast<quint8>(lanrdp::FrameType::FileEnd),
        5000);

    sendResult(wire.peerSide.get(), 92, false, QStringLiteral("无法写入接收目录：拒绝访问"));
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 5000);
    QVERIFY(!result.ok);
    QCOMPARE(result.message,
             QStringLiteral("对方接收失败：无法写入接收目录：拒绝访问"));
    QVERIFY(!sender.busy());
}

// 对端一直不回执：超时失败，不能把发送端永远挂在 AwaitingResult。
void TestFileSender::resultTimeoutFails()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("timeout.bin"), makeContent(1024));
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    sender.setResultTimeoutMs(150);
    QCOMPARE(sender.resultTimeoutMs(), 150);
    RunResult result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 93));
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 3000);
    QVERIFY(!result.ok);
    QCOMPARE(result.message, QStringLiteral("等待对方确认超时"));
    QVERIFY(!sender.busy());
}

// 对端在 HEADER 阶段就拒收（目录不可写 / 超限）：发送端可能还在 Sending，
// 必须立刻停发报失败，而不是把剩余块倒完再干等回执超时。
void TestFileSender::earlyFailureDuringSendingStopsTransfer()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray content = makeContent(6 * 1024 * 1024 + 55);
    const QString    path    = writeTempFile(dir, QStringLiteral("early.bin"), content);
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult result;
    watch(&sender, &result);

    // 对端一看到 HEADER 就拒收
    QObject::connect(wire.peerSide.get(), &lanrdp::Session::frameReceived,
                     wire.peerSide.get(),
                     [&wire](const lanrdp::Frame &frame) {
                         if (frame.type != static_cast<quint8>(lanrdp::FrameType::FileHeader))
                             return;
                         const auto header = lanrdp::decodeFileHeader(frame.payload);
                         if (header.has_value())
                             sendResult(wire.peerSide.get(), header->transferId, false,
                                        QStringLiteral("无法写入接收目录：拒绝访问"));
                     });

    QVERIFY(sender.start(path, 97));
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 3000);
    QVERIFY(!result.ok);
    QCOMPARE(result.message,
             QStringLiteral("对方接收失败：无法写入接收目录：拒绝访问"));
    QVERIFY(!sender.busy());
    QVERIFY2(sender.sentBytes() < quint64(content.size()), "拒收后不该把整份文件都发完");
}

// 串路 / 迟到的回执（transferId 不符）必须忽略，继续等自己的那一笔。
void TestFileSender::ignoresMismatchedResult()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("mismatch.bin"), makeContent(1024));
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 94));
    QTRY_VERIFY_WITH_TIMEOUT(
        !wire.frames.isEmpty()
            && wire.frames.last().type == static_cast<quint8>(lanrdp::FrameType::FileEnd),
        5000);

    sendResult(wire.peerSide.get(), 999, true);
    QTest::qWait(150);
    QCOMPARE(result.count, 0);
    QVERIFY(sender.busy());

    sendResult(wire.peerSide.get(), 94, true);
    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 5000);
    QVERIFY(result.ok);
    QVERIFY(!sender.busy());
}

// 等回执期间取消：本地收场，不再发 FILE_CANCEL（对端已收完 / 已结束这一笔），
// 之后迟到的回执也必须被忽略。
void TestFileSender::cancelWhileAwaitingResultSendsNoCancelFrame()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("cancel-await.bin"), makeContent(1024));
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 95));
    QTRY_VERIFY_WITH_TIMEOUT(
        !wire.frames.isEmpty()
            && wire.frames.last().type == static_cast<quint8>(lanrdp::FrameType::FileEnd),
        5000);

    sender.cancel();
    QCOMPARE(result.count, 1);
    QVERIFY(!result.ok);
    QCOMPARE(result.message, QStringLiteral("已取消发送"));
    QVERIFY(!sender.busy());

    // 迟到的成功回执不该把已经取消的传输翻成成功
    sendResult(wire.peerSide.get(), 95, true);
    QTest::qWait(150);
    QCOMPARE(result.count, 1);
    QVERIFY(!result.ok);

    for (const lanrdp::Frame &frame : wire.frames) {
        QVERIFY2(frame.type != static_cast<quint8>(lanrdp::FrameType::FileCancel),
                 "等回执期间取消不该再发 FILE_CANCEL");
    }
}

// 等回执时文件通道断开：立即失败，不干等到超时。
void TestFileSender::disconnectWhileAwaitingResultFails()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writeTempFile(dir, QStringLiteral("drop.bin"), makeContent(1024));
    QVERIFY(!path.isEmpty());

    Wire wire;
    QVERIFY(setupWire(&wire));
    wire.autoAck = false;

    lanrdp::FileSender sender(wire.senderSide.get());
    wire.resultSink = [&sender](const lanrdp::FileResult &r) { sender.onResult(r); };
    RunResult result;
    watch(&sender, &result);

    QVERIFY(sender.start(path, 96));
    QTRY_VERIFY_WITH_TIMEOUT(
        !wire.frames.isEmpty()
            && wire.frames.last().type == static_cast<quint8>(lanrdp::FrameType::FileEnd),
        5000);

    // 本地 socket 直接断开：FileSender 听 socket::disconnected
    wire.senderSide->socket()->abort();

    QTRY_COMPARE_WITH_TIMEOUT(result.count, 1, 3000);
    QVERIFY(!result.ok);
    QCOMPARE(result.message, QStringLiteral("等待对方确认时文件通道断开"));
    QVERIFY(!sender.busy());
}

QTEST_GUILESS_MAIN(TestFileSender)
#include "test_filesender.moc"
