#include <QtTest/QtTest>

#include <QImage>
#include <QPixmap>

#include "host/ScreenCapturer.h"
#include "protocol/Cursor.h"
#include "viewer/ScreenRenderer.h"

// 协议 v8 远端光标：两帧编解码、DXGI 指针形状解码、控制端归一化还原与渲染叠层。
class TestCursor : public QObject
{
    Q_OBJECT

private slots:
    void cursorPosRoundTripAndRejectsBadPayload();
    void cursorShapeRoundTripAndRejectsBadPayload();
    void decodesMonochromePointerShape();
    void decodesColorAndMaskedPointerShapes();
    void decodeDxgiPointerShapeRejectsMalformedInput();
    void resolvesPointerUpdateKeepingHiddenCursorInsideMonitor();
    void pointerFallbackSubtractsHotspotForTopLeft();
    void hiddenPointerOutsideMonitorStaysInvisible();
    void remoteCursorRectMapsNormalizedGeometry();
    void rendererRemoteCursorLifecycleAndLocalCursor();
    void rendererDrawsRemoteCursorAtPosition();
};

void TestCursor::cursorPosRoundTripAndRejectsBadPayload()
{
    lanrdp::CursorPos pos;
    pos.visible = true;
    pos.nx      = 0x1234;
    pos.ny      = 0xABCD;

    const QByteArray payload = lanrdp::encodeCursorPos(pos);
    QCOMPARE(payload.size(), lanrdp::kCursorPosPayloadSize);

    const auto decoded = lanrdp::decodeCursorPos(payload);
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->visible, true);
    QCOMPARE(decoded->nx, quint16(0x1234));
    QCOMPARE(decoded->ny, quint16(0xABCD));

    pos.visible = false;
    const auto hidden = lanrdp::decodeCursorPos(lanrdp::encodeCursorPos(pos));
    QVERIFY(hidden.has_value());
    QCOMPARE(hidden->visible, false);

    // 长度不对 / 保留位非 0 都必须拒收（不能把脏载荷当状态用）
    QVERIFY(!lanrdp::decodeCursorPos(QByteArray()).has_value());
    QVERIFY(!lanrdp::decodeCursorPos(payload.left(4)).has_value());
    QVERIFY(!lanrdp::decodeCursorPos(payload + QByteArray(1, '\0')).has_value());

    QByteArray reserved = payload;
    reserved[0] = char(0x03);
    QVERIFY(!lanrdp::decodeCursorPos(reserved).has_value());
}

void TestCursor::cursorShapeRoundTripAndRejectsBadPayload()
{
    lanrdp::CursorShape shape;
    shape.width  = 2;
    shape.height = 2;
    shape.normW  = 1000;
    shape.normH  = 2000;
    shape.pixels.resize(2 * 2 * 4);
    for (int i = 0; i < shape.pixels.size(); ++i)
        shape.pixels[i] = char(i + 1);

    const QByteArray payload = lanrdp::encodeCursorShape(shape);
    QVERIFY(!payload.isEmpty());
    QCOMPARE(payload.size(), lanrdp::kCursorShapeHeaderSize + shape.pixels.size());

    const auto decoded = lanrdp::decodeCursorShape(payload);
    QVERIFY(decoded.has_value());
    QCOMPARE(decoded->width, shape.width);
    QCOMPARE(decoded->height, shape.height);
    QCOMPARE(decoded->normW, shape.normW);
    QCOMPARE(decoded->normH, shape.normH);
    QCOMPARE(decoded->pixels, shape.pixels);

    const QImage image = lanrdp::cursorShapeImage(*decoded);
    QCOMPARE(image.size(), QSize(2, 2));
    QCOMPARE(image.format(), QImage::Format_ARGB32_Premultiplied);
    QCOMPARE(QByteArray(reinterpret_cast<const char *>(image.constBits()), image.sizeInBytes()),
             shape.pixels);

    // 编码侧拒发非法形状
    lanrdp::CursorShape bad = shape;
    bad.width = 0;
    QVERIFY(lanrdp::encodeCursorShape(bad).isEmpty());
    bad = shape;
    bad.width = lanrdp::kCursorMaxDimension + 1;
    bad.pixels.resize(int(bad.width) * bad.height * 4);
    QVERIFY(lanrdp::encodeCursorShape(bad).isEmpty());
    bad = shape;
    bad.normW = 0;
    QVERIFY(lanrdp::encodeCursorShape(bad).isEmpty());
    bad = shape;
    bad.pixels.chop(1);
    QVERIFY(lanrdp::encodeCursorShape(bad).isEmpty());
    QVERIFY(lanrdp::cursorShapeImage(bad).isNull());

    // 解码侧：短头 / 尺寸越界 / 归一化尺寸为 0 / 载荷长度多一字节少一字节都拒收
    QVERIFY(!lanrdp::decodeCursorShape(payload.left(lanrdp::kCursorShapeHeaderSize - 1)).has_value());
    QVERIFY(!lanrdp::decodeCursorShape(payload + QByteArray(1, '\0')).has_value());
    QVERIFY(!lanrdp::decodeCursorShape(payload.left(payload.size() - 1)).has_value());

    QByteArray zeroWidth = payload;
    zeroWidth[0] = 0;
    zeroWidth[1] = 0;
    QVERIFY(!lanrdp::decodeCursorShape(zeroWidth).has_value());

    QByteArray hugeWidth = payload;
    hugeWidth[0] = char(lanrdp::kCursorMaxDimension + 1);
    hugeWidth[1] = 0;
    QVERIFY(!lanrdp::decodeCursorShape(hugeWidth).has_value());

    QByteArray zeroNorm = payload;
    zeroNorm[4] = 0;
    zeroNorm[5] = 0;
    QVERIFY(!lanrdp::decodeCursorShape(zeroNorm).has_value());
}

void TestCursor::decodesMonochromePointerShape()
{
    // width=8 height=2 pitch=1：AND 掩码 2 行 + XOR 掩码 2 行，每行 1 字节（MSB 优先）
    // 第 0 行: AND=0xA0 (1010 0000), XOR=0x60 (0110 0000)
    //   x0 透明 / x1 纯白 / x2 反色(近似不透明黑) / x3 纯黑 / x4..7 纯黑
    // 第 1 行: AND=0x00, XOR=0xFF -> 全白
    QByteArray raw;
    raw.append(char(0xA0));
    raw.append(char(0x00));
    raw.append(char(0x60));
    raw.append(char(0xFF));

    const QImage image = lanrdp::decodeDxgiPointerShape(1, 8, 2, 1, raw);
    QVERIFY(!image.isNull());
    QCOMPARE(image.size(), QSize(8, 2));
    QCOMPARE(image.format(), QImage::Format_ARGB32_Premultiplied);

    QCOMPARE(image.pixel(0, 0), qRgba(0, 0, 0, 0));
    QCOMPARE(image.pixel(1, 0), qRgba(255, 255, 255, 255));
    QCOMPARE(image.pixel(2, 0), qRgba(0, 0, 0, 255));   // 反色 -> 不透明黑
    QCOMPARE(image.pixel(3, 0), qRgba(0, 0, 0, 255));
    QCOMPARE(image.pixel(7, 0), qRgba(0, 0, 0, 255));
    for (int x = 0; x < 8; ++x)
        QCOMPARE(image.pixel(x, 1), qRgba(255, 255, 255, 255));
}

void TestCursor::decodesColorAndMaskedPointerShapes()
{
    // COLOR：32bpp BGRA 非预乘 alpha，解码后统一成预乘
    QByteArray colorRaw;
    colorRaw.append(char(10));   // B
    colorRaw.append(char(20));   // G
    colorRaw.append(char(30));   // R
    colorRaw.append(char(128));  // A
    const QImage color = lanrdp::decodeDxgiPointerShape(2, 1, 1, 4, colorRaw);
    QVERIFY(!color.isNull());
    QCOMPARE(color.pixel(0, 0), qRgba(15, 10, 5, 128));   // 30*128/255=15, 20*128/255=10, 10*128/255=5

    QByteArray transparentRaw(4, '\0');
    const QImage transparent = lanrdp::decodeDxgiPointerShape(2, 1, 1, 4, transparentRaw);
    QVERIFY(!transparent.isNull());
    QCOMPARE(transparent.pixel(0, 0), qRgba(0, 0, 0, 0));

    // MASKED_COLOR：alpha=0 覆盖屏幕；alpha=0xFF 且 RGB 全 0 为透明；其余反色近似不透明黑
    QByteArray maskedRaw;
    maskedRaw.append(char(1)).append(char(2)).append(char(3)).append(char(0x00));    // 不透明 RGB
    maskedRaw.append(char(0)).append(char(0)).append(char(0)).append(char(0xFF));    // 透明
    maskedRaw.append(char(9)).append(char(8)).append(char(7)).append(char(0xFF));    // 反色 -> 不透明黑
    const QImage masked = lanrdp::decodeDxgiPointerShape(4, 3, 1, 12, maskedRaw);
    QVERIFY(!masked.isNull());
    QCOMPARE(masked.size(), QSize(3, 1));
    QCOMPARE(masked.pixel(0, 0), qRgba(3, 2, 1, 255));
    QCOMPARE(masked.pixel(1, 0), qRgba(0, 0, 0, 0));
    QCOMPARE(masked.pixel(2, 0), qRgba(0, 0, 0, 255));
}

void TestCursor::decodeDxgiPointerShapeRejectsMalformedInput()
{
    // 未知类型 / 零尺寸 / 行距不足 / 缓冲截断
    QVERIFY(lanrdp::decodeDxgiPointerShape(3, 1, 1, 4, QByteArray(4, '\0')).isNull());
    QVERIFY(lanrdp::decodeDxgiPointerShape(2, 0, 1, 4, QByteArray(4, '\0')).isNull());
    QVERIFY(lanrdp::decodeDxgiPointerShape(2, 1, 1, 3, QByteArray(4, '\0')).isNull());
    QVERIFY(lanrdp::decodeDxgiPointerShape(2, 2, 2, 8, QByteArray(4, '\0')).isNull());
    QVERIFY(lanrdp::decodeDxgiPointerShape(1, 9, 1, 1, QByteArray(2, '\0')).isNull());  // pitch*8 < width
    QVERIFY(lanrdp::decodeDxgiPointerShape(1, 8, 2, 1, QByteArray(3, '\0')).isNull()); // 缺行
    QVERIFY(lanrdp::decodeDxgiPointerShape(1, 8, 0, 1, QByteArray(4, '\0')).isNull());
    QVERIFY(lanrdp::decodeDxgiPointerShape(2, 300, 1, 1200, QByteArray(1200, '\0')).isNull());
}

void TestCursor::resolvesPointerUpdateKeepingHiddenCursorInsideMonitor()
{
    // 被抓显示器在屏幕上的矩形 (100,50 200x100)。
    const QRect monitor(100, 50, 200, 100);

    // DXGI 报可见：用它的坐标（相对输出左上角），GetCursorPos 不参与。
    const lanrdp::PointerUpdate shown =
        lanrdp::resolvePointerUpdate(true, 100, 50, false, 0, 0, monitor, 200, 100);
    QVERIFY(shown.visible);
    QCOMPARE(shown.nx, quint16(32768));
    QCOMPARE(shown.ny, quint16(32768));

    // DXGI 报不可见（Windows「打字时隐藏指针」），但真实光标仍在本屏内 ⇒ 保持可见。
    const lanrdp::PointerUpdate typing =
        lanrdp::resolvePointerUpdate(false, 0, 0, true, 200, 100, monitor, 200, 100);
    QVERIFY(typing.visible);
    QCOMPARE(typing.nx, quint16(32768));
    QCOMPARE(typing.ny, quint16(32768));

    // 本屏左上角 / 右下角边界都算屏内。
    const lanrdp::PointerUpdate topLeft =
        lanrdp::resolvePointerUpdate(false, 0, 0, true, 100, 50, monitor, 200, 100);
    QVERIFY(topLeft.visible);
    QCOMPARE(topLeft.nx, quint16(0));
    QCOMPARE(topLeft.ny, quint16(0));
    const lanrdp::PointerUpdate bottomRight =
        lanrdp::resolvePointerUpdate(false, 0, 0, true, 299, 149, monitor, 200, 100);
    QVERIFY(bottomRight.visible);
    QCOMPARE(bottomRight.nx, quint16(65207));
    QCOMPARE(bottomRight.ny, quint16(64880));
}

void TestCursor::pointerFallbackSubtractsHotspotForTopLeft()
{
    const QRect monitor(100, 50, 200, 100);

    // GetCursorPos 给的是热点位置；协议传的是形状左上角 ⇒ 回报位置要减热点。
    // 光标点 (200,100) 在显示器内 local=(100,50)，热点 (4,8) ⇒ 左上角 local=(96,42)。
    const lanrdp::PointerUpdate fallback =
        lanrdp::resolvePointerUpdate(false, 0, 0, true, 200, 100, monitor, 200, 100, 4, 8);
    QVERIFY(fallback.visible);
    QCOMPARE(fallback.nx, quint16(31457));
    QCOMPARE(fallback.ny, quint16(27525));

    // DXGI 直接给的坐标已经是左上角：热点参数不参与。
    const lanrdp::PointerUpdate dxgi =
        lanrdp::resolvePointerUpdate(true, 96, 42, false, 0, 0, monitor, 200, 100, 4, 8);
    QVERIFY(dxgi.visible);
    QCOMPARE(dxgi.nx, fallback.nx);
    QCOMPARE(dxgi.ny, fallback.ny);

    // 光标点贴着本屏左上角：左上角会探出屏外（负值），仍算可见并钳到 0/0。
    const lanrdp::PointerUpdate edge =
        lanrdp::resolvePointerUpdate(false, 0, 0, true, 100, 50, monitor, 200, 100, 4, 8);
    QVERIFY(edge.visible);
    QCOMPARE(edge.nx, quint16(0));
    QCOMPARE(edge.ny, quint16(0));
}

void TestCursor::hiddenPointerOutsideMonitorStaysInvisible()
{
    const QRect monitor(100, 50, 200, 100);

    // 真实光标移出本屏（多屏的相邻屏）⇒ 回报不可见。
    QVERIFY(!lanrdp::resolvePointerUpdate(false, 0, 0, true, 99, 100, monitor, 200, 100).visible);
    QVERIFY(!lanrdp::resolvePointerUpdate(false, 0, 0, true, 300, 100, monitor, 200, 100).visible);
    QVERIFY(!lanrdp::resolvePointerUpdate(false, 0, 0, true, 200, 49, monitor, 200, 100).visible);
    QVERIFY(!lanrdp::resolvePointerUpdate(false, 0, 0, true, 200, 150, monitor, 200, 100).visible);

    // 拿不到真实位置时不敢猜可见（保守回报不可见）。
    QVERIFY(!lanrdp::resolvePointerUpdate(false, 0, 0, false, 200, 100, monitor, 200, 100).visible);
    QVERIFY(!lanrdp::resolvePointerUpdate(false, 0, 0, true, 200, 100, monitor, 0, 100).visible);
}

void TestCursor::remoteCursorRectMapsNormalizedGeometry()
{
    const QRect target(10, 20, 100, 100);
    // nx=32768/65535 -> 50；ny=16384 -> 25；normW=6554 -> 10；normH=13107 -> 20
    QCOMPARE(lanrdp::ScreenRenderer::remoteCursorRect(target, 32768, 16384, 6554, 13107),
             QRect(10 + 50, 20 + 25, 10, 20));

    // 位置可以落在画面右 / 下边缘（光标形状左上角探出 screen 时被钳到 65535）
    const QRect wide(10, 20, 200, 100);
    QCOMPARE(lanrdp::ScreenRenderer::remoteCursorRect(wide, 65535, 0, 3277, 6554),
             QRect(210, 20, 10, 10));

    // 尺寸为 0 / 目标矩形非法 -> 不画
    QVERIFY(!lanrdp::ScreenRenderer::remoteCursorRect(target, 0, 0, 0, 100).isValid());
    QVERIFY(!lanrdp::ScreenRenderer::remoteCursorRect(target, 0, 0, 100, 0).isValid());
    QVERIFY(!lanrdp::ScreenRenderer::remoteCursorRect(QRect(), 0, 0, 100, 100).isValid());
}

void TestCursor::rendererRemoteCursorLifecycleAndLocalCursor()
{
    lanrdp::ScreenRenderer renderer;
    QImage frame(100, 100, QImage::Format_ARGB32);
    frame.fill(Qt::darkBlue);
    renderer.setFrame(frame);
    renderer.resize(100, 100);
    renderer.setInputEnabled(true);
    QCOMPARE(renderer.cursor().shape(), Qt::ArrowCursor);   // 没远端光标时用普通箭头（不是十字）

    QImage shape(8, 8, QImage::Format_ARGB32_Premultiplied);
    shape.fill(qRgba(255, 0, 0, 255));
    renderer.setRemoteCursorShape(shape, 6554, 6554);
    QVERIFY(!renderer.remoteCursorVisible());
    QCOMPARE(renderer.cursor().shape(), Qt::ArrowCursor);

    renderer.setRemoteCursorPos(true, 32768, 32768);
    QVERIFY(renderer.remoteCursorVisible());
    QCOMPARE(renderer.cursor().shape(), Qt::BlankCursor);   // 远端光标可见 -> 藏掉本机箭头

    // 远端隐藏（移出被抓屏等）-> 本机普通箭头回来，不是十字
    renderer.setRemoteCursorPos(false, 32768, 32768);
    QVERIFY(!renderer.remoteCursorVisible());
    QCOMPARE(renderer.cursor().shape(), Qt::ArrowCursor);

    // 断线灰显期间即使可见状态残留也不画远端光标
    renderer.setRemoteCursorPos(true, 32768, 32768);
    renderer.setStale(true);
    QCOMPARE(renderer.cursor().shape(), Qt::ArrowCursor);
    renderer.setStale(false);
    QCOMPARE(renderer.cursor().shape(), Qt::BlankCursor);

    // 连接拆除 / 清帧：光标状态一起复位
    renderer.resetRemoteCursor();
    QVERIFY(!renderer.remoteCursorVisible());
    QCOMPARE(renderer.cursor().shape(), Qt::ArrowCursor);
    renderer.setRemoteCursorPos(true, 1, 2);
    renderer.setRemoteCursorShape(shape, 6554, 6554);
    renderer.clear();
    QVERIFY(!renderer.remoteCursorVisible());
    QVERIFY(!renderer.hasFrame());
}

void TestCursor::rendererDrawsRemoteCursorAtPosition()
{
    lanrdp::ScreenRenderer renderer;
    renderer.setMinimumSize(0, 0);
    renderer.setFixedSize(320, 240);
    renderer.setInputHintEnabled(false);   // 关掉「点击画面即可控制」的暗色叠层，便于比对像素
    QImage frame(320, 240, QImage::Format_ARGB32);
    frame.fill(Qt::darkBlue);
    renderer.setFrame(frame);

    QImage shape(8, 8, QImage::Format_ARGB32_Premultiplied);
    shape.fill(qRgba(255, 0, 0, 255));
    // normW=2048 -> 320 宽上约 10px，normH=2731 -> 240 高上约 10px；
    // 位置 (32768,16384) -> (160,60)。
    renderer.setRemoteCursorShape(shape, 2048, 2731);
    renderer.setRemoteCursorPos(true, 32768, 16384);

    QPixmap pixmap(renderer.size());
    renderer.render(&pixmap);
    const QImage out = pixmap.toImage();
    QCOMPARE(out.pixelColor(165, 65), QColor(255, 0, 0));     // 光标内部
    QCOMPARE(out.pixelColor(2, 2), QColor(Qt::darkBlue));     // 远离光标仍是画面

    // 位置挪走后旧位置恢复画面、新位置出现光标
    renderer.setRemoteCursorPos(true, 0, 0);
    renderer.render(&pixmap);
    const QImage moved = pixmap.toImage();
    QCOMPARE(moved.pixelColor(165, 65), QColor(Qt::darkBlue));
    QCOMPARE(moved.pixelColor(5, 5), QColor(255, 0, 0));

    // 不可见时不画
    renderer.setRemoteCursorPos(false, 0, 0);
    renderer.render(&pixmap);
    QCOMPARE(pixmap.toImage().pixelColor(5, 5), QColor(Qt::darkBlue));
}

QTEST_MAIN(TestCursor)
#include "test_cursor.moc"
