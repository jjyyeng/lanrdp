#include <QtTest/QtTest>

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>
#include <random>

#include "net/Discovery.h"
#include "protocol/AudioChunk.h"
#include "protocol/Clipboard.h"
#include "protocol/FileChannel.h"
#include "protocol/FileTransfer.h"
#include "protocol/Frame.h"
#include "protocol/H264Frame.h"
#include "protocol/InputEvent.h"
#include "protocol/ScreenControl.h"
#include "protocol/ScreenFrame.h"

// 协议解析的鲁棒性（fuzz 风格）：用**固定种子**的随机字节与「合法样本变异」
// 喂给每个解码器与帧解析器，断言两件事：
//   1. 不崩、不越界、不做出荒唐分配（用返回 nullopt / 拒绝即可）；
//   2. 凡是**接受**了的输入，返回对象必须满足该类自身的边界契约
//      （尺寸有上限、块长不超约定、音频整帧对齐、文件名净化后无路径成分…）。
//
// 不做覆盖率反馈，只做确定性属性测试 —— 目标是拦住「手写长度校验漏一条边」，
// 并且每次构建都能复现同一批样本。

namespace {

std::mt19937 makeRng()
{
    return std::mt19937(0x4C524456u);   // 'L','R','D','V'，固定种子
}

QByteArray randomBytes(std::mt19937 &rng, int maxLen)
{
    const int len = static_cast<int>(rng() % static_cast<unsigned>(maxLen + 1));
    QByteArray out;
    out.resize(len);
    for (int i = 0; i < len; ++i)
        out[i] = static_cast<char>(rng() & 0xFFu);
    return out;
}

void appendU32LE(QByteArray &out, quint32 v)
{
    out.append(static_cast<char>(v & 0xFFu));
    out.append(static_cast<char>((v >> 8) & 0xFFu));
    out.append(static_cast<char>((v >> 16) & 0xFFu));
    out.append(static_cast<char>((v >> 24) & 0xFFu));
}

quint32 readU32LE(const QByteArray &data, qsizetype at)
{
    return static_cast<quint32>(static_cast<quint8>(data.at(at)))
           | (static_cast<quint32>(static_cast<quint8>(data.at(at + 1))) << 8)
           | (static_cast<quint32>(static_cast<quint8>(data.at(at + 2))) << 16)
           | (static_cast<quint32>(static_cast<quint8>(data.at(at + 3))) << 24);
}

struct Coverage
{
    int accepted = 0;
};

// 把同一份字节喂给**所有**载荷解码器，并在解码器「接受」时校验其对外契约。
void exerciseDecoders(const QByteArray &payload, Coverage *cover)
{
    using namespace lanrdp;

    // ---- 输入事件 ----
    if (const auto ev = decodeInputEvent(payload)) {
        const bool known = ev->kind == InputKind::MouseMove
                           || ev->kind == InputKind::MouseButton
                           || ev->kind == InputKind::MouseWheel
                           || ev->kind == InputKind::KeyDown
                           || ev->kind == InputKind::KeyUp;
        QVERIFY(known);
        const QByteArray re = encodeInputEvent(*ev);
        QVERIFY(!re.isEmpty());
        const auto again = decodeInputEvent(re);
        QVERIFY(again.has_value());
        QCOMPARE(encodeInputEvent(*again), re);
        ++cover->accepted;
    }

    // ---- 文本直送 ----
    if (const auto text = decodeInputText(payload)) {
        QVERIFY(!text->isEmpty());
        QVERIFY(text->size() <= static_cast<int>(kMaxInputTextUnits));
        const QByteArray re = encodeInputText(*text);
        QVERIFY(!re.isEmpty());
        const auto again = decodeInputText(re);
        QVERIFY(again.has_value());
        QCOMPARE(*again, *text);
        ++cover->accepted;
    }

    // ---- 文件通道 hello（协议 v9）----
    if (const auto hello = decodeHandshakeHello(payload)) {
        if (hello->role == HandshakeHello::Role::Control) {
            QVERIFY(payload.isEmpty());
        } else {
            QCOMPARE(hello->role, HandshakeHello::Role::File);
            QCOMPARE(hello->ticket.size(), qsizetype(kFileChannelTicketSize));
            QCOMPARE(payload.size(), qsizetype(1) + qsizetype(kFileChannelTicketSize));
            QCOMPARE(static_cast<quint8>(payload.at(0)), quint8(0x01));
            QCOMPARE(encodeFileChannelHello(hello->ticket), payload);
        }
        ++cover->accepted;
    }

    // ---- 文件三帧 ----
    if (const auto h = decodeFileHeader(payload)) {
        QVERIFY(!h->name.isEmpty());
        QVERIFY(h->totalSize != 0);
        const QByteArray re = encodeFileHeader(*h);
        QVERIFY(!re.isEmpty());
        const auto h2 = decodeFileHeader(re);
        QVERIFY(h2.has_value());
        QCOMPARE(h2->transferId, h->transferId);
        QCOMPARE(h2->name, h->name);
        QCOMPARE(h2->totalSize, h->totalSize);
        ++cover->accepted;
    }
    if (const auto c = decodeFileChunk(payload)) {
        QVERIFY(!c->data.isEmpty());
        QVERIFY(c->data.size() <= kFileChunkSize);
        const QByteArray re = encodeFileChunk(*c);
        QVERIFY(!re.isEmpty());
        const auto c2 = decodeFileChunk(re);
        QVERIFY(c2.has_value());
        QCOMPARE(c2->transferId, c->transferId);
        QCOMPARE(c2->offset, c->offset);
        QCOMPARE(c2->data, c->data);
        ++cover->accepted;
    }
    if (const auto e = decodeFileEnd(payload)) {
        QCOMPARE(e->sha256.size(), kSha256Size);
        const QByteArray re = encodeFileEnd(*e);
        QVERIFY(!re.isEmpty());
        const auto e2 = decodeFileEnd(re);
        QVERIFY(e2.has_value());
        QCOMPARE(e2->transferId, e->transferId);
        QCOMPARE(e2->bytesSent, e->bytesSent);
        QCOMPARE(e2->sha256, e->sha256);
        ++cover->accepted;
    }
    if (const auto id = decodeFileCancel(payload)) {
        const QByteArray re = encodeFileCancel(*id);
        QCOMPARE(re.size(), int(kFileCancelSize));
        const auto again = decodeFileCancel(re);
        QVERIFY(again.has_value());
        QCOMPARE(*again, *id);
        ++cover->accepted;
    }

    // ---- 剪贴板 ----
    if (const auto t = decodeClipboardText(payload)) {
        QVERIFY(payload.size() <= static_cast<qsizetype>(kClipboardMaxBytes));
        // 本用例输入上限 1024 B：重新编码后仍应在上限内（防「解码接受、编码拒发」的不对称）
        QVERIFY(encodeClipboardText(t->text).has_value());
        ++cover->accepted;
    }
    if (const auto cf = decodeClipboardFiles(payload)) {
        QVERIFY(!cf->names.isEmpty());
        QVERIFY(cf->names.size() <= kClipboardMaxFiles);
        for (const QString &name : cf->names)
            QVERIFY(!name.isEmpty());
        ++cover->accepted;
    }

    // ---- 音频 ----
    if (const auto cfg = decodeAudioConfig(payload)) {
        QVERIFY(isValidAudioFormat(*cfg));
        const QByteArray re = encodeAudioConfig(*cfg);
        QCOMPARE(re.size(), kAudioConfigSize);
        const auto cfg2 = decodeAudioConfig(re);
        QVERIFY(cfg2.has_value());
        QCOMPARE(cfg2->sampleRate, cfg->sampleRate);
        QCOMPARE(cfg2->channels, cfg->channels);
        QCOMPARE(cfg2->bitsPerSample, cfg->bitsPerSample);
        QCOMPARE(cfg2->blockMs, cfg->blockMs);
        ++cover->accepted;
    }
    if (const auto chunk = decodeAudioData(payload)) {
        QVERIFY(chunk->pcm.size() % 2 == 0);
        ++cover->accepted;
    }
    {
        static const AudioFormat kFmt{48000, 2, kAudioBitsPerSample, 20};
        if (const auto chunk = decodeAudioData(payload, &kFmt)) {
            const qint64 align = audioBlockAlign(kFmt);
            QVERIFY(align > 0);
            QVERIFY(chunk->pcm.size() % align == 0);
        }
    }

    // ---- H.264 ----
    if (const auto h = decodeH264Frame(payload)) {
        QVERIFY(isValidH264Size(h->width, h->height));
        QVERIFY(!h->bitstream.isEmpty());
        QCOMPARE(payload.size(), qsizetype(kH264FrameHeaderSize) + h->bitstream.size());
        ++cover->accepted;
    }

    // ---- 多屏 ----
    if (const auto list = decodeScreenList(payload)) {
        QVERIFY(isValidScreenList(*list));
        QVERIFY(list->screens.size() >= 1 && list->screens.size() <= kMaxScreens);
        ++cover->accepted;
    }
    if (const auto idx = decodeScreenSelect(payload)) {
        QVERIFY(*idx < kMaxScreens);
        ++cover->accepted;
    }

    // ---- 裸帧 ----
    {
        const QImage img = decodeRawFrame(payload);
        if (!img.isNull()) {
            QVERIFY(img.width() > 0 && img.width() <= 16384);
            QVERIFY(img.height() > 0 && img.height() <= 16384);
            QCOMPARE(img.format(), QImage::Format_ARGB32);
            const qsizetype need = qsizetype(kRawFrameHeaderSize)
                                   + qsizetype(img.width()) * 4 * img.height();
            QVERIFY(payload.size() >= need);
            ++cover->accepted;
        }
    }

    // ---- 发现报文 ----
    if (const auto b = decodeBeacon(payload)) {
        QVERIFY(b->port != 0);
        QVERIFY(b->instanceId != 0);
        ++cover->accepted;
    }

    // ---- 文件名净化：任何字节流都不许变成带路径成分 / 空串 ----
    const QString sanitized = sanitizeFileName(QString::fromUtf8(payload));
    QVERIFY(!sanitized.isEmpty());
    QVERIFY(!sanitized.contains(QLatin1Char('/')));
    QVERIFY(!sanitized.contains(QLatin1Char('\\')));
    QVERIFY(!sanitized.endsWith(QLatin1Char('.')));
    QVERIFY(!sanitized.endsWith(QLatin1Char(' ')));
}

} // namespace

class TestProtocolFuzz : public QObject
{
    Q_OBJECT

private slots:
    // Frame::tryParse / parse / serialize 的解析属性（固定种子随机字节）
    void frameParserPropertiesHoldForRandomInput();
    // 合法帧拼接随机前缀 / 后缀，按 offset 解析仍须精确
    void offsetParsingRoundTripsRandomFrames();
    // 载荷上限边界（默认 32 MiB 与鉴权前 64 KiB）
    void payloadLimitBoundaries();
    // 随机字节 + 边界图案喂所有解码器：不崩，接受的输入满足边界契约
    void decodersSurviveRandomBytes();
    // 合法样本逐字节变异：不崩，且解码器接受的仍满足边界契约
    void mutatedValidSamplesStayInBounds();
};

void TestProtocolFuzz::frameParserPropertiesHoldForRandomInput()
{
    using namespace lanrdp;

    std::mt19937 rng = makeRng();

    for (int iter = 0; iter < 4000; ++iter) {
        QByteArray data = randomBytes(rng, 80);

        // 大多数样本给一个「看起来像真的」帧头，逼解析器走到长度判断
        if (rng() % 4 != 0) {
            if (data.size() < qsizetype(kHeaderSize))
                data.resize(kHeaderSize);
            data[0] = 'L';
            data[1] = 'R';
            data[2] = static_cast<char>(kVersion);
            data[3] = static_cast<char>(rng() & 0xFFu);

            const std::uint32_t limit = (rng() & 1u) ? kMaxPreAuthPayloadLen : kMaxPayloadLen;
            std::uint32_t len = 0;
            switch (rng() % 7) {
            case 0: len = 0; break;
            case 1: len = 4; break;
            case 2: len = static_cast<std::uint32_t>(data.size() - qsizetype(kHeaderSize)); break;
            case 3: len = limit; break;
            case 4: len = limit + 1; break;
            case 5: len = 0xFFFFFFFFu; break;
            default: len = rng() & 0xFFu; break;
            }
            data[4] = static_cast<char>(len & 0xFFu);
            data[5] = static_cast<char>((len >> 8) & 0xFFu);
            data[6] = static_cast<char>((len >> 16) & 0xFFu);
            data[7] = static_cast<char>((len >> 24) & 0xFFu);
        }

        const std::uint32_t limit = (rng() & 1u) ? kMaxPreAuthPayloadLen : kMaxPayloadLen;
        const int offsetRange = static_cast<int>(data.size()) + 3;
        const qsizetype offset =
            static_cast<qsizetype>(static_cast<int>(rng() % static_cast<unsigned>(offsetRange))) - 1;

        Frame     out;
        out.type    = 0xAA;
        out.payload = QByteArrayLiteral("sentinel");
        qsizetype consumed = -123;

        const ParseStatus st = Frame::tryParse(data, &out, &consumed, offset, limit);

        // 不带输出指针的调用必须给出同样的判定
        QCOMPARE(Frame::tryParse(data, nullptr, nullptr, offset, limit), st);

        if (offset < 0 || offset > data.size()) {
            QCOMPARE(st, ParseStatus::Invalid);
            QCOMPARE(consumed, qsizetype(-123));
            QCOMPARE(out.payload, QByteArrayLiteral("sentinel"));
            continue;
        }

        const qsizetype avail = data.size() - offset;

        if (st == ParseStatus::Ok) {
            QVERIFY(consumed >= qsizetype(kHeaderSize));
            QVERIFY(consumed <= avail);
            QVERIFY(out.payload.size() <= static_cast<qsizetype>(limit));
            QCOMPARE(out.version, quint8(kVersion));
            QCOMPARE(out.serialize(), data.mid(offset, consumed));

            // 同一段字节再解析一次结果必须一致
            Frame     out2;
            qsizetype consumed2 = 0;
            QCOMPARE(Frame::tryParse(data, &out2, &consumed2, offset, limit), ParseStatus::Ok);
            QCOMPARE(consumed2, consumed);
            QCOMPARE(out2.type, out.type);
            QCOMPARE(out2.payload, out.payload);

            // 截到恰好一帧时 Frame::parse 也应接受
            const auto one = Frame::parse(data.mid(offset, consumed));
            QVERIFY(one.has_value());
            QCOMPARE(one->type, out.type);
            QCOMPARE(one->payload, out.payload);
        } else if (st == ParseStatus::Incomplete) {
            QCOMPARE(consumed, qsizetype(-123));
            if (avail < qsizetype(kHeaderSize))
                continue;
            QCOMPARE(static_cast<quint8>(data.at(offset)), quint8('L'));
            QCOMPARE(static_cast<quint8>(data.at(offset + 1)), quint8('R'));
            QCOMPARE(static_cast<quint8>(data.at(offset + 2)), quint8(kVersion));
            const quint32 len = readU32LE(data, offset + 4);
            QVERIFY(len <= limit);
            QVERIFY(avail < qsizetype(kHeaderSize) + qsizetype(len));
        } else {
            QCOMPARE(consumed, qsizetype(-123));
            QVERIFY2(avail >= qsizetype(kHeaderSize),
                     "不足 8 字节时 offset 合法只能是 Incomplete");
            const bool magicOk = static_cast<quint8>(data.at(offset)) == quint8('L')
                                 && static_cast<quint8>(data.at(offset + 1)) == quint8('R');
            const bool versionOk = static_cast<quint8>(data.at(offset + 2)) == quint8(kVersion);
            const quint32 len    = readU32LE(data, offset + 4);
            QVERIFY2(!magicOk || !versionOk || len > limit,
                     "判 Invalid 必须至少有一条头部检查失败");
        }
    }
}

void TestProtocolFuzz::offsetParsingRoundTripsRandomFrames()
{
    using namespace lanrdp;

    std::mt19937 rng = makeRng();

    for (int i = 0; i < 300; ++i) {
        Frame f;
        f.type    = static_cast<std::uint8_t>(rng() & 0xFFu);
        f.payload = randomBytes(rng, 64);

        const QByteArray wire = f.serialize();
        QVERIFY(wire.size() >= qsizetype(kHeaderSize));
        QCOMPARE(wire.size(), qsizetype(kHeaderSize) + f.payload.size());

        const QByteArray prefix = randomBytes(rng, 17);
        const QByteArray suffix = randomBytes(rng, 7);
        const QByteArray buf    = prefix + wire + suffix;

        Frame     out;
        qsizetype consumed = 0;
        QCOMPARE(Frame::tryParse(buf, &out, &consumed, prefix.size(), kMaxPayloadLen),
                 ParseStatus::Ok);
        QCOMPARE(consumed, wire.size());
        QCOMPARE(out.type, f.type);
        QCOMPARE(out.payload, f.payload);

        // offset 从 0 直接解 wire：结果必须一致
        Frame     flat;
        qsizetype flatConsumed = 0;
        QCOMPARE(Frame::tryParse(wire, &flat, &flatConsumed, 0, kMaxPayloadLen),
                 ParseStatus::Ok);
        QCOMPARE(flatConsumed, wire.size());
        QCOMPARE(flat.type, f.type);
        QCOMPARE(flat.payload, f.payload);
    }
}

void TestProtocolFuzz::payloadLimitBoundaries()
{
    using namespace lanrdp;

    Frame f;
    f.type    = 0x01;
    f.payload = QByteArray(static_cast<int>(kMaxPreAuthPayloadLen), '\x5A');
    const QByteArray wire = f.serialize();
    QVERIFY(!wire.isEmpty());

    Frame     out;
    qsizetype consumed = 0;

    // 恰好等于上限：接受
    QCOMPARE(Frame::tryParse(wire, &out, &consumed, 0, kMaxPreAuthPayloadLen),
             ParseStatus::Ok);
    QCOMPARE(consumed, wire.size());
    QCOMPARE(out.payload.size(), qsizetype(kMaxPreAuthPayloadLen));

    // 比上限多一个字节：Invalid（不是 Incomplete，不能等）
    QCOMPARE(Frame::tryParse(wire, &out, &consumed, 0, kMaxPreAuthPayloadLen - 1),
             ParseStatus::Invalid);

    // 默认上限（32 MiB）下同一帧当然合法
    QCOMPARE(Frame::tryParse(wire, &out, &consumed, 0, kMaxPayloadLen), ParseStatus::Ok);

    // 声明的长度在上限之外、实际字节也没到：必须直接 Invalid
    QByteArray headerOnly;
    headerOnly.append('L');
    headerOnly.append('R');
    headerOnly.append(static_cast<char>(kVersion));
    headerOnly.append(char(0x02));
    appendU32LE(headerOnly, kMaxPreAuthPayloadLen + 1);
    QCOMPARE(Frame::tryParse(headerOnly, &out, &consumed, 0, kMaxPreAuthPayloadLen),
             ParseStatus::Invalid);

    // 声明的长度 = 上限、但数据不足：Incomplete（该等就等，不是损坏）
    QByteArray waitMore;
    waitMore.append('L');
    waitMore.append('R');
    waitMore.append(static_cast<char>(kVersion));
    waitMore.append(char(0x02));
    appendU32LE(waitMore, kMaxPreAuthPayloadLen);
    QCOMPARE(Frame::tryParse(waitMore, &out, &consumed, 0, kMaxPreAuthPayloadLen),
             ParseStatus::Incomplete);
}

void TestProtocolFuzz::decodersSurviveRandomBytes()
{
    using namespace lanrdp;

    Coverage cover;

    // 1) 固定种子的纯随机字节
    std::mt19937 rng = makeRng();
    for (int i = 0; i < 1500; ++i) {
        const int maxLen = (i % 10 == 0) ? 512 : 96;
        exerciseDecoders(randomBytes(rng, maxLen), &cover);
    }

    // 2) 各边界长度 × 常量 / 交替图案（覆盖 0/1 字节、全部 0xFF 之类的截断路径）
    const int lengths[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 16, 17, 20,
                           24, 32, 33, 64, 128, 255, 256, 512, 1024};
    for (int len : lengths) {
        for (int pattern = 0; pattern < 5; ++pattern) {
            QByteArray p;
            p.resize(len);
            for (int i = 0; i < len; ++i) {
                switch (pattern) {
                case 0: p[i] = '\x00'; break;
                case 1: p[i] = '\xFF'; break;
                case 2: p[i] = '\x7F'; break;
                case 3: p[i] = static_cast<char>(0x80); break;
                default: p[i] = static_cast<char>(i * 7 + 3); break;
                }
            }
            exerciseDecoders(p, &cover);
        }
    }

    // 3) 几组刻意构造的「荒唐字段」：确保越界值被挡在分配之前
    {
        QByteArray raw;
        appendU32LE(raw, 0xFFFFFFFFu);
        appendU32LE(raw, 0xFFFFFFFFu);
        raw.append(QByteArray(16, '\x00'));
        exerciseDecoders(raw, &cover);
    }
    {
        QByteArray h264;
        appendU32LE(h264, kH264MaxDimension + 1);
        appendU32LE(h264, 1);
        h264.append('\x01');
        h264.append(QByteArrayLiteral("bitstream"));
        exerciseDecoders(h264, &cover);
    }
    {
        QByteArray files;
        files.append(char(0xFF));
        files.append(char(0xFF));   // count 声明巨大
        files.append(QByteArrayLiteral("x"));
        exerciseDecoders(files, &cover);
    }
    {
        QByteArray screen;
        screen.append(char(kScreenControlVersion));
        screen.append(char(0xFF));   // 屏数越界
        screen.append(char(0));
        exerciseDecoders(screen, &cover);
    }
    {
        QByteArray audio;
        audio.append(QByteArray(8, '\x00'));
        audio.append('\x01');   // 奇数 PCM 长度
        exerciseDecoders(audio, &cover);
    }

    // 这些样本里必然有能被接受的（空文本 / 全 0 的 FILE_END 等）—— 防止整条用例空过
    QVERIFY2(cover.accepted > 0, "解码器一个都没接受过，样本构造有问题");
}

void TestProtocolFuzz::mutatedValidSamplesStayInBounds()
{
    using namespace lanrdp;

    // 用各编码器造一批**确实合法**的样本
    QList<QByteArray> samples;

    {
        InputEvent ev;
        ev.kind = InputKind::MouseMove;
        ev.nx   = 40000;
        ev.ny   = 1234;
        samples << encodeInputEvent(ev);
        ev.kind = InputKind::MouseButton;
        ev.button = MouseButtonId::Left;
        ev.pressed = true;
        samples << encodeInputEvent(ev);
        ev.kind = InputKind::MouseWheel;
        ev.wheelDelta = -120;
        samples << encodeInputEvent(ev);
        ev.kind = InputKind::KeyDown;
        ev.vk   = 0x41;
        ev.flags = InputFlagExtended;
        samples << encodeInputEvent(ev);
        ev.kind = InputKind::KeyUp;
        samples << encodeInputEvent(ev);
        samples << encodeInputText(QStringLiteral("中文 hello 😀"));
    }
    {
        samples << encodeFileChannelHello(QByteArray(kFileChannelTicketSize, '\x5A'));
        QByteArray wrongRole(kFileChannelTicketSize + 1, '\x5A');
        wrongRole[0] = '\x02';
        samples << wrongRole;
        samples << QByteArray(kFileChannelTicketSize, '\x5A');   // 少了角色字节
    }
    {
        FileHeader h;
        h.transferId = 7;
        h.name       = QStringLiteral("report-2026.pdf");
        h.totalSize  = 123456;
        samples << encodeFileHeader(h);

        FileChunk c;
        c.transferId = 7;
        c.offset     = 4096;
        c.data       = QByteArrayLiteral("chunk-payload-0123456789");
        samples << encodeFileChunk(c);

        FileEnd e;
        e.transferId = 7;
        e.bytesSent  = 123456;
        e.sha256     = QByteArray(kSha256Size, '\x3C');
        samples << encodeFileEnd(e);

        samples << encodeFileCancel(7);
    }
    {
        const auto text = encodeClipboardText(QStringLiteral("剪贴板 hello 123"));
        if (text)
            samples << *text;
        const auto files = encodeClipboardFiles({QStringLiteral("a.txt"), QStringLiteral("目录/b.bin")});
        if (files)
            samples << *files;
    }
    {
        const AudioFormat fmt{48000, 2, kAudioBitsPerSample, 20};
        samples << encodeAudioConfig(fmt);
        samples << encodeAudioData(987654, QByteArray(1920, '\x11'));   // 20 ms 双声道 16-bit
    }
    {
        H264Frame h;
        h.width     = 1920;
        h.height    = 1080;
        h.keyframe  = true;
        h.bitstream = QByteArrayLiteral("\x00\x00\x00\x01\x67\x42\x00\x1F");
        samples << encodeH264Frame(h);
    }
    {
        ScreenList list;
        ScreenInfo primary;
        primary.width   = 1920;
        primary.height  = 1080;
        primary.primary = true;
        ScreenInfo second;
        second.x      = 1920;
        second.width  = 2560;
        second.height = 1440;
        list.screens  = {primary, second};
        list.current  = 1;
        samples << encodeScreenList(list);
        samples << encodeScreenSelect(1);
    }
    {
        QImage img(4, 3, QImage::Format_ARGB32);
        img.fill(0xFF203040u);
        samples << encodeRawFrame(img);
    }
    {
        Beacon b;
        b.instanceId = 0x12345678u;
        b.port       = 9000;
        b.name       = QStringLiteral("desktop-test");
        samples << encodeBeacon(b);
    }
    {
        Frame f;
        f.type    = static_cast<std::uint8_t>(FrameType::InputEvent);
        f.payload = QByteArrayLiteral("not-a-valid-input-payload");
        samples << f.serialize();
    }

    Coverage cover;

    // 合法样本本身必须先被接受并满足契约（防「只测变异后的拒绝路径」）
    for (const QByteArray &s : samples) {
        QVERIFY(!s.isEmpty());
        exerciseDecoders(s, &cover);
    }
    const int acceptedOnValid = cover.accepted;
    QVERIFY2(acceptedOnValid >= 12,
             qPrintable(QStringLiteral("合法样本接受数偏低：%1").arg(acceptedOnValid)));

    std::mt19937 rng = makeRng();
    for (const QByteArray &sample : samples) {
        for (int k = 0; k < 120; ++k) {
            QByteArray m = sample;
            switch (rng() % 6) {
            case 0:
                m[static_cast<int>(rng() % static_cast<unsigned>(m.size()))] ^=
                    static_cast<char>(1u << (rng() % 8));
                break;
            case 1:
                m[static_cast<int>(rng() % static_cast<unsigned>(m.size()))] =
                    static_cast<char>(rng() & 0xFFu);
                break;
            case 2:
                m.truncate(static_cast<int>(rng() % static_cast<unsigned>(m.size())));
                break;
            case 3:
                m.append(static_cast<char>(rng() & 0xFFu));
                break;
            case 4:
                m.insert(static_cast<int>(rng() % static_cast<unsigned>(m.size() + 1)),
                         static_cast<char>(rng() & 0xFFu));
                break;
            default:
                m = randomBytes(rng, 96);
                break;
            }

            exerciseDecoders(m, &cover);

            // 同一批变异也喂给帧解析器
            Frame     out;
            qsizetype consumed = 0;
            const ParseStatus st = Frame::tryParse(m, &out, &consumed, 0, kMaxPayloadLen);
            if (st == ParseStatus::Ok) {
                QVERIFY(consumed > 0 && consumed <= m.size());
                QCOMPARE(out.serialize(), m.mid(0, consumed));
            }
        }
    }
}

QTEST_GUILESS_MAIN(TestProtocolFuzz)
#include "test_protocol_fuzz.moc"
