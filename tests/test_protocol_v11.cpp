#include <QtTest/QtTest>

#include "protocol/FileChannel.h"
#include "protocol/FileTransfer.h"
#include "protocol/Frame.h"
#include "protocol/ScreenCurtain.h"

// 协议 v11 新帧的编解码契约：
//   · FILE_RESULT（27）：文件通道回执，固定 5 字节 + 可选 UTF-8 原因（≤512 B）
//   · SCREEN_CURTAIN（28）：隐私遮挡状态帧，恰 1 字节 0/1
class TestProtocolV11 : public QObject
{
    Q_OBJECT

private slots:
    void fileResultSuccessRoundTrips();
    void fileResultFailureRoundTrips();
    void fileResultTruncatesReasonOnUtf8Boundary();
    void fileResultRejectsMalformedPayload();
    void screenCurtainRoundTrips();
    void screenCurtainRejectsMalformedPayload();
    void frameClassification();
};

void TestProtocolV11::fileResultSuccessRoundTrips()
{
    lanrdp::FileResult result;
    result.transferId = 0x01020304u;
    result.ok         = true;
    result.reason     = QStringLiteral("成功时不带原因");

    const QByteArray payload = lanrdp::encodeFileResult(result);
    QCOMPARE(payload.size(), int(lanrdp::kFileResultFixedSize));
    // 小端 transferId + status=0
    QCOMPARE(static_cast<quint8>(payload.at(0)), quint8(0x04));
    QCOMPARE(static_cast<quint8>(payload.at(1)), quint8(0x03));
    QCOMPARE(static_cast<quint8>(payload.at(2)), quint8(0x02));
    QCOMPARE(static_cast<quint8>(payload.at(3)), quint8(0x01));
    QCOMPARE(static_cast<quint8>(payload.at(4)), quint8(0));

    const auto decoded = lanrdp::decodeFileResult(payload);
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->transferId, 0x01020304u);
    QVERIFY(decoded->ok);
    QVERIFY(decoded->reason.isEmpty());
}

void TestProtocolV11::fileResultFailureRoundTrips()
{
    lanrdp::FileResult result;
    result.transferId = 42u;
    result.ok         = false;
    result.reason     = QStringLiteral("无法写入接收目录：拒绝访问");

    const QByteArray payload = lanrdp::encodeFileResult(result);
    QVERIFY(payload.size() > int(lanrdp::kFileResultFixedSize));
    QCOMPARE(static_cast<quint8>(payload.at(4)), quint8(1));

    const auto decoded = lanrdp::decodeFileResult(payload);
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->transferId, 42u);
    QVERIFY(!decoded->ok);
    QCOMPARE(decoded->reason, result.reason);
}

void TestProtocolV11::fileResultTruncatesReasonOnUtf8Boundary()
{
    // 300 个 3 字节汉字 = 900 字节：必须截到 ≤512 且不切断多字节字符
    lanrdp::FileResult result;
    result.transferId = 7u;
    result.ok         = false;
    result.reason     = QString(300, QChar(0x9519));

    const QByteArray payload = lanrdp::encodeFileResult(result);
    QVERIFY(payload.size() <= int(lanrdp::kFileResultFixedSize + lanrdp::kFileResultMaxReason));
    QVERIFY(payload.size() > int(lanrdp::kFileResultFixedSize));
    QCOMPARE((payload.size() - int(lanrdp::kFileResultFixedSize)) % 3, 0);

    const auto decoded = lanrdp::decodeFileResult(payload);
    QVERIFY(decoded.has_value());
    QVERIFY(!decoded->ok);
    QCOMPARE(decoded->reason.size() * 3, payload.size() - int(lanrdp::kFileResultFixedSize));
    QVERIFY(decoded->reason == QString(decoded->reason.size(), QChar(0x9519)));
}

void TestProtocolV11::fileResultRejectsMalformedPayload()
{
    // 短于固定头 / 超过上限
    for (int len : {0, 1, 4}) {
        const QByteArray tooShort(len, '\0');
        QVERIFY2(!lanrdp::decodeFileResult(tooShort).has_value(),
                 qPrintable(QStringLiteral("len=%1 应被拒").arg(len)));
    }
    QByteArray tooLong(static_cast<int>(lanrdp::kFileResultFixedSize + lanrdp::kFileResultMaxReason + 1),
                       'x');
    tooLong[4] = char(1);
    QVERIFY(!lanrdp::decodeFileResult(tooLong).has_value());

    // status 只认 0 / 1
    QByteArray bad = lanrdp::encodeFileResult({ 1u, false, QStringLiteral("x") });
    bad[4] = char(2);
    QVERIFY(!lanrdp::decodeFileResult(bad).has_value());
    bad[4] = char(0xFF);
    QVERIFY(!lanrdp::decodeFileResult(bad).has_value());

    // 成功回执带多余 reason 字节：仍按成功解，且 reason 清空
    QByteArray okWithJunk = lanrdp::encodeFileResult({ 9u, true, {} });
    okWithJunk.append("junk");
    const auto decoded = lanrdp::decodeFileResult(okWithJunk);
    QVERIFY(decoded.has_value());
    QVERIFY(decoded->ok);
    QVERIFY(decoded->reason.isEmpty());
}

void TestProtocolV11::screenCurtainRoundTrips()
{
    const QByteArray on = lanrdp::encodeScreenCurtain(true);
    QCOMPARE(on.size(), int(lanrdp::kScreenCurtainSize));
    QCOMPARE(on, QByteArray(1, char(1)));
    const auto decodedOn = lanrdp::decodeScreenCurtain(on);
    QVERIFY(decodedOn.has_value());
    QVERIFY(*decodedOn);

    const QByteArray off = lanrdp::encodeScreenCurtain(false);
    QCOMPARE(off.size(), int(lanrdp::kScreenCurtainSize));
    QCOMPARE(off, QByteArray(1, char(0)));
    const auto decodedOff = lanrdp::decodeScreenCurtain(off);
    QVERIFY(decodedOff.has_value());
    QVERIFY(!*decodedOff);
}

void TestProtocolV11::screenCurtainRejectsMalformedPayload()
{
    QVERIFY(!lanrdp::decodeScreenCurtain(QByteArray()).has_value());
    QVERIFY(!lanrdp::decodeScreenCurtain(QByteArray(2, char(1))).has_value());
    QVERIFY(!lanrdp::decodeScreenCurtain(QByteArray(1, char(2))).has_value());
    QVERIFY(!lanrdp::decodeScreenCurtain(QByteArray(1, char(0xFF))).has_value());
}

void TestProtocolV11::frameClassification()
{
    // FILE_RESULT 只在文件通道合法；SCREEN_CURTAIN 走控制通道（不能落进文件通道）
    QVERIFY(lanrdp::isFileRelatedFrame(
        static_cast<std::uint8_t>(lanrdp::FrameType::FileResult)));
    QVERIFY(!lanrdp::isFileRelatedFrame(
        static_cast<std::uint8_t>(lanrdp::FrameType::ScreenCurtain)));
}

QTEST_GUILESS_MAIN(TestProtocolV11)
#include "test_protocol_v11.moc"
