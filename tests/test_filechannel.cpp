#include <QtTest/QtTest>

#include "protocol/FileChannel.h"
#include "protocol/Frame.h"

// 协议 v9 文件通道 + v10 口令 KDF + v11 文件回执 / 遮挡状态帧：
// 文件通道握手载荷编解码 + FILE_CHANNEL_TICKET 帧 + 帧分类边界。
class TestFileChannel : public QObject
{
    Q_OBJECT

private slots:
    void versionIsEleven();
    void emptyHandshakeReqDecodesAsControl();
    void fileHelloRoundTrips();
    void rejectsMalformedHello();
    void encodeRejectsWrongTicketSize();
    void fileChannelTicketFrameRoundTrips();
    void isFileRelatedFrameBoundaries();

    // 协议层不变量：文件通道票据帧不会被当成文件类帧
    void ticketFrameIsNotFileRelated();
};

void TestFileChannel::versionIsEleven()
{
    // v9 文件通道 / v10 口令 KDF / v11 FILE_RESULT + SCREEN_CURTAIN；
    // 帧类型 26 保持不变，27 / 28 为 v11 新增。
    QCOMPARE(lanrdp::kVersion, quint8(11));
    QCOMPARE(static_cast<std::uint8_t>(lanrdp::FrameType::FileChannelTicket), std::uint8_t(26));
    QCOMPARE(static_cast<std::uint8_t>(lanrdp::FrameType::FileResult), std::uint8_t(27));
    QCOMPARE(static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain), std::uint8_t(28));
}

void TestFileChannel::emptyHandshakeReqDecodesAsControl()
{
    const auto hello = lanrdp::decodeHandshakeHello(QByteArray());
    QVERIFY(hello.has_value());
    QCOMPARE(hello->role, lanrdp::HandshakeHello::Role::Control);
    QVERIFY(hello->ticket.isEmpty());
}

void TestFileChannel::fileHelloRoundTrips()
{
    QByteArray ticket(lanrdp::kFileChannelTicketSize, '\0');
    for (int i = 0; i < ticket.size(); ++i)
        ticket[i] = static_cast<char>(i + 1);

    const QByteArray payload = lanrdp::encodeFileChannelHello(ticket);
    QCOMPARE(payload.size(), 1 + int(lanrdp::kFileChannelTicketSize));
    QCOMPARE(quint8(payload.at(0)), quint8(0x01));

    const auto hello = lanrdp::decodeHandshakeHello(payload);
    QVERIFY(hello.has_value());
    QCOMPARE(hello->role, lanrdp::HandshakeHello::Role::File);
    QCOMPARE(hello->ticket, ticket);
}

void TestFileChannel::rejectsMalformedHello()
{
    const QByteArray ticket(lanrdp::kFileChannelTicketSize, 'A');
    const QByteArray good = lanrdp::encodeFileChannelHello(ticket);

    // 长度错误：1 / 32 / 34 字节
    for (int len : {1, 32, 34}) {
        QByteArray bad = good.left(len);
        if (len == 34)
            bad.append(char(0x00));
        QVERIFY2(!lanrdp::decodeHandshakeHello(bad).has_value(),
                 qPrintable(QStringLiteral("len=%1 应被拒").arg(len)));
    }

    // 角色字节错误（长度对但首字节不是 0x01）
    QByteArray wrongRole = good;
    wrongRole[0] = char(0x02);
    QVERIFY(!lanrdp::decodeHandshakeHello(wrongRole).has_value());
    wrongRole[0] = char(0x00);
    QVERIFY(!lanrdp::decodeHandshakeHello(wrongRole).has_value());

    // 任意随机字节（长度对、首字节 0x01 以外一律拒）
    QByteArray random(33, '\0');
    for (int i = 0; i < random.size(); ++i)
        random[i] = static_cast<char>((i * 37 + 11) & 0xFF);
    QVERIFY(!lanrdp::decodeHandshakeHello(random).has_value());
}

void TestFileChannel::encodeRejectsWrongTicketSize()
{
    QVERIFY(lanrdp::encodeFileChannelHello(QByteArray()).isEmpty());
    QVERIFY(lanrdp::encodeFileChannelHello(QByteArray(31, 'x')).isEmpty());
    QVERIFY(lanrdp::encodeFileChannelHello(QByteArray(33, 'x')).isEmpty());
    QCOMPARE(lanrdp::encodeFileChannelHello(QByteArray(32, 'x')).size(), 33);
}

void TestFileChannel::fileChannelTicketFrameRoundTrips()
{
    const QByteArray ticket(lanrdp::kFileChannelTicketSize, '\x5a');

    lanrdp::Frame f;
    f.type    = static_cast<std::uint8_t>(lanrdp::FrameType::FileChannelTicket);
    f.payload = ticket;

    const QByteArray wire = f.serialize();
    QCOMPARE(quint8(wire.at(2)), quint8(lanrdp::kVersion));

    const auto parsed = lanrdp::Frame::parse(wire);
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->type, static_cast<std::uint8_t>(lanrdp::FrameType::FileChannelTicket));
    QCOMPARE(parsed->payload.size(), 32);
    QCOMPARE(parsed->payload, ticket);
}

void TestFileChannel::isFileRelatedFrameBoundaries()
{
    const auto isFile = [](lanrdp::FrameType t) {
        return lanrdp::isFileRelatedFrame(static_cast<std::uint8_t>(t));
    };

    QVERIFY(isFile(lanrdp::FrameType::ClipboardFiles));
    QVERIFY(isFile(lanrdp::FrameType::FileHeader));
    QVERIFY(isFile(lanrdp::FrameType::FileChunk));
    QVERIFY(isFile(lanrdp::FrameType::FileEnd));
    QVERIFY(isFile(lanrdp::FrameType::FileCancel));
    QVERIFY(isFile(lanrdp::FrameType::FileResult));

    QVERIFY(!isFile(lanrdp::FrameType::HandshakeReq));
    QVERIFY(!isFile(lanrdp::FrameType::HandshakeOk));
    QVERIFY(!isFile(lanrdp::FrameType::ScreenFrameRaw));
    QVERIFY(!isFile(lanrdp::FrameType::ScreenFrameH264));
    QVERIFY(!isFile(lanrdp::FrameType::InputEvent));
    QVERIFY(!isFile(lanrdp::FrameType::InputText));
    QVERIFY(!isFile(lanrdp::FrameType::TokenReq));
    QVERIFY(!isFile(lanrdp::FrameType::ClipboardText));
    QVERIFY(!isFile(lanrdp::FrameType::Heartbeat));
    QVERIFY(!isFile(lanrdp::FrameType::AudioConfig));
    QVERIFY(!isFile(lanrdp::FrameType::AudioData));
    QVERIFY(!isFile(lanrdp::FrameType::ScreenList));
    QVERIFY(!isFile(lanrdp::FrameType::ScreenSelect));
    QVERIFY(!isFile(lanrdp::FrameType::CursorPos));
    QVERIFY(!isFile(lanrdp::FrameType::CursorShape));
    QVERIFY(!lanrdp::isFileRelatedFrame(0));
    QVERIFY(!lanrdp::isFileRelatedFrame(255));
}

void TestFileChannel::ticketFrameIsNotFileRelated()
{
    QVERIFY(!lanrdp::isFileRelatedFrame(
        static_cast<std::uint8_t>(lanrdp::FrameType::FileChannelTicket)));
}

QTEST_MAIN(TestFileChannel)
#include "test_filechannel.moc"
