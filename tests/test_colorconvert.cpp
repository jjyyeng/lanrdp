#include <QtTest/QtTest>

#include <QByteArray>
#include <QImage>
#include <QVector>

#include <cstring>
#include <thread>

#include "common/ColorConvert.h"

// BGRA -> NV12 色彩转换
// 采用 BT.601 有限范围（video range）：Y 落在 16..235，Cb/Cr 落在 16..240。
class TestColorConvert : public QObject
{
    Q_OBJECT

private slots:
    void blackAndWhiteHitLegalRangeEnds();
    void primariesMatchBt601();
    void producesNv12LayoutWithAveragedChroma();
    void honoursSourceStride();
    void handlesOddDimensions();
    void rejectsInvalidInput();
    void nv12RoundTripsBackToRgb();
    // 大尺寸走行级并行，结果必须与串行逐像素一致
    void parallelFullSizeMatchesReference();
    // 多个解码线程同时转换（一控多）时，结果不能互相干扰
    void concurrentConversionsStayCorrect();

    // 转换 + 缩放（把「写全尺寸 ARGB32」这一步省掉）
    void scaledConversionFitsRequestedBox();
    void scaledConversionKeepsAspectRatio();
    void scaledConversionNeverUpscales();
    void scaledConversionSamplesSourceRegion();
    void scaledConversionFallsBackOnDegenerateBox();
    // 收益守卫的阈值定档（1/4）：面积比 > 1/4 回退全尺寸，恰好 1/4 仍缩
    void scaledConversionSkipsWhenNotWorthIt();
    void scaledConversionThresholdBoundaryIsInclusive();
    // 大框缩放走行级并行，不能漏写任何一段行
    void scaledConversionParallelCoversEveryRow();
};

namespace {

// 生成一张 width x height 的 BGRA 图，stride 可控（默认紧凑）
QByteArray makeBgra(int width, int height, const QVector<QRgb> &pixels, int stride = 0)
{
    const int rowBytes = stride > 0 ? stride : width * 4;
    QByteArray data(rowBytes * height, '\0');
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const QRgb c = pixels.at(y * width + x);
            char *p = data.data() + y * rowBytes + x * 4;
            p[0] = static_cast<char>(qBlue(c));
            p[1] = static_cast<char>(qGreen(c));
            p[2] = static_cast<char>(qRed(c));
            p[3] = static_cast<char>(255);
        }
    }
    return data;
}

QVector<QRgb> solid(int width, int height, QRgb color)
{
    QVector<QRgb> pixels(width * height);
    pixels.fill(color);
    return pixels;
}

int yAt(const QByteArray &nv12, int width, int x, int y)
{
    return static_cast<quint8>(nv12.at(y * width + x));
}

// NV12 的 UV 平面在 Y 平面之后，交织为 U,V,U,V...
int uvAt(const QByteArray &nv12, int width, int height, int cx, int cy)
{
    const int chromaWidth = (width + 1) / 2;
    const int base        = width * height + (cy * chromaWidth + cx) * 2;
    return static_cast<quint8>(nv12.at(base));
}

int uvAtV(const QByteArray &nv12, int width, int height, int cx, int cy)
{
    const int chromaWidth = (width + 1) / 2;
    const int base        = width * height + (cy * chromaWidth + cx) * 2 + 1;
    return static_cast<quint8>(nv12.at(base));
}

// 确定性伪随机的 NV12 缓冲：全 0 或纯色会让切块错误藏起来。
QByteArray makeNv12(int yStride, int height)
{
    QByteArray data(yStride * height + yStride * ((height + 1) / 2), '\0');
    quint32    seed = 0x12345678u;
    for (int i = 0; i < data.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        data.data()[i] = static_cast<char>((seed >> 16) & 0xFF);
    }
    return data;
}

// 串行参照物：逐像素一轮到底，作为并行切块的对拍基准。
QImage referenceNv12ToArgb32(const uchar *nv12, int yStride, int width, int height)
{
    const uchar *yPlane  = nv12;
    const uchar *uvPlane = nv12 + static_cast<qsizetype>(yStride) * height;

    QImage image(width, height, QImage::Format_ARGB32);
    for (int y = 0; y < height; ++y) {
        auto        *dst   = reinterpret_cast<QRgb *>(image.scanLine(y));
        const uchar *yRow  = yPlane + static_cast<qsizetype>(y) * yStride;
        const uchar *uvRow = uvPlane + static_cast<qsizetype>(y / 2) * yStride;

        for (int x = 0; x < width; ++x) {
            const int c = x - (x % 2);
            const int Y = yRow[x] - 16;
            const int U = uvRow[c] - 128;
            const int V = uvRow[c + 1] - 128;

            const int r = (298 * Y + 409 * V + 128) >> 8;
            const int g = (298 * Y - 100 * U - 208 * V + 128) >> 8;
            const int b = (298 * Y + 516 * U + 128) >> 8;
            dst[x]      = qRgba(r < 0 ? 0 : (r > 255 ? 255 : r),
                                g < 0 ? 0 : (g > 255 ? 255 : g),
                                b < 0 ? 0 : (b > 255 ? 255 : b),
                                255);
        }
    }
    return image;
}

} // namespace

void TestColorConvert::blackAndWhiteHitLegalRangeEnds()
{
    {
        const QByteArray src = makeBgra(4, 4, solid(4, 4, qRgb(255, 255, 255)));
        const QByteArray nv12 = lanrdp::bgraToNv12(
            reinterpret_cast<const uchar *>(src.constData()), 4 * 4, 4, 4);
        QCOMPARE(nv12.size(), 4 * 4 + 2 * 2 * 2);
        QCOMPARE(yAt(nv12, 4, 0, 0), 235);              // 白 -> Y 上限
        QCOMPARE(uvAt(nv12, 4, 4, 0, 0), 128);          // 无色度
        QCOMPARE(uvAtV(nv12, 4, 4, 0, 0), 128);
    }
    {
        const QByteArray src = makeBgra(4, 4, solid(4, 4, qRgb(0, 0, 0)));
        const QByteArray nv12 = lanrdp::bgraToNv12(
            reinterpret_cast<const uchar *>(src.constData()), 4 * 4, 4, 4);
        QCOMPARE(yAt(nv12, 4, 0, 0), 16);               // 黑 -> Y 下限
        QCOMPARE(uvAt(nv12, 4, 4, 0, 0), 128);
        QCOMPARE(uvAtV(nv12, 4, 4, 0, 0), 128);
    }
}

void TestColorConvert::primariesMatchBt601()
{
    struct Case { QRgb color; int y; int u; int v; const char *name; };
    const Case cases[] = {
        {qRgb(255, 0, 0),   82,  90, 240, "red"},
        {qRgb(0, 255, 0),  144,  54,  34, "green"},
        {qRgb(0, 0, 255),   41, 240, 110, "blue"},
    };

    for (const Case &c : cases) {
        const QByteArray src  = makeBgra(2, 2, solid(2, 2, c.color));
        const QByteArray nv12 = lanrdp::bgraToNv12(
            reinterpret_cast<const uchar *>(src.constData()), 2 * 4, 2, 2);

        // 整数定点与浮点 BT.601 之间允许 ±2 的舍入差
        QVERIFY2(qAbs(yAt(nv12, 2, 0, 0) - c.y) <= 2,
                 qPrintable(QStringLiteral("%1 Y: got %2 want %3")
                                .arg(QLatin1String(c.name))
                                .arg(yAt(nv12, 2, 0, 0))
                                .arg(c.y)));
        QVERIFY2(qAbs(uvAt(nv12, 2, 2, 0, 0) - c.u) <= 2,
                 qPrintable(QStringLiteral("%1 U: got %2 want %3")
                                .arg(QLatin1String(c.name))
                                .arg(uvAt(nv12, 2, 2, 0, 0))
                                .arg(c.u)));
        QVERIFY2(qAbs(uvAtV(nv12, 2, 2, 0, 0) - c.v) <= 2,
                 qPrintable(QStringLiteral("%1 V: got %2 want %3")
                                .arg(QLatin1String(c.name))
                                .arg(uvAtV(nv12, 2, 2, 0, 0))
                                .arg(c.v)));
    }
}

void TestColorConvert::producesNv12LayoutWithAveragedChroma()
{
    // 左半黑右半白：色度应取四像素平均后的中性灰，Y 则左右不同
    QVector<QRgb> pixels(4 * 4);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
            pixels[y * 4 + x] = (x < 2) ? qRgb(0, 0, 0) : qRgb(255, 255, 255);

    const QByteArray src  = makeBgra(4, 4, pixels);
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 4 * 4, 4, 4);

    // 尺寸：Y 平面 + (w/2 * h/2) 个交织 UV 对
    QCOMPARE(nv12.size(), 4 * 4 + 2 * 2 * 2);

    QCOMPARE(yAt(nv12, 4, 0, 0), 16);    // 左：黑
    QCOMPARE(yAt(nv12, 4, 3, 0), 235);   // 右：白

    // 第一个色度块覆盖左侧 2x2（全黑）-> 中性
    QCOMPARE(uvAt(nv12, 4, 4, 0, 0), 128);
    QCOMPARE(uvAtV(nv12, 4, 4, 0, 0), 128);
    // 第二个色度块覆盖右侧 2x2（全白）-> 中性
    QCOMPARE(uvAt(nv12, 4, 4, 1, 0), 128);
    QCOMPARE(uvAtV(nv12, 4, 4, 1, 0), 128);
}

void TestColorConvert::honoursSourceStride()
{
    // 同样内容，但源每行后面留 64 字节padding；结果必须与紧凑时一致
    QVector<QRgb> pixels(8 * 4);
    for (int i = 0; i < pixels.size(); ++i)
        pixels[i] = qRgb((i * 7) % 256, (i * 13) % 256, (i * 29) % 256);

    const QByteArray tight  = makeBgra(8, 4, pixels, 8 * 4);
    const QByteArray padded = makeBgra(8, 4, pixels, 8 * 4 + 64);

    const QByteArray a = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(tight.constData()), 8 * 4, 8, 4);
    const QByteArray b = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(padded.constData()), 8 * 4 + 64, 8, 4);

    QVERIFY(!a.isEmpty());
    QCOMPARE(a, b);
}

void TestColorConvert::handlesOddDimensions()
{
    // 奇数宽高不能越界；色度平面向上取整
    const QByteArray src  = makeBgra(5, 3, solid(5, 3, qRgb(10, 200, 30)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 5 * 4, 5, 3);

    QCOMPARE(nv12.size(), 5 * 3 + 3 * 2 * 2);   // chroma 3x2
}

void TestColorConvert::rejectsInvalidInput()
{
    const QByteArray src = makeBgra(4, 4, solid(4, 4, qRgb(1, 2, 3)));
    const auto         p = reinterpret_cast<const uchar *>(src.constData());

    QVERIFY(lanrdp::bgraToNv12(nullptr, 16, 4, 4).isEmpty());
    QVERIFY(lanrdp::bgraToNv12(p, 16, 0, 4).isEmpty());
    QVERIFY(lanrdp::bgraToNv12(p, 16, 4, 0).isEmpty());
    QVERIFY(lanrdp::bgraToNv12(p, 8, 4, 4).isEmpty());   // stride 小于一行
}

void TestColorConvert::nv12RoundTripsBackToRgb()
{
    // 有限范围的 YUV 本身有损，纯色往返后允许 ±4 的通道误差
    const QRgb colors[] = {qRgb(255, 255, 255), qRgb(0, 0, 0), qRgb(255, 0, 0),
                           qRgb(0, 255, 0),     qRgb(0, 0, 255), qRgb(64, 128, 192)};

    for (const QRgb color : colors) {
        const int      side = 8;
        const QByteArray src = makeBgra(side, side, solid(side, side, color));
        const QByteArray nv12 = lanrdp::bgraToNv12(
            reinterpret_cast<const uchar *>(src.constData()), side * 4, side, side);
        QVERIFY(!nv12.isEmpty());

        const QImage image = lanrdp::nv12ToArgb32(
            reinterpret_cast<const uchar *>(nv12.constData()), side, side, side);
        QVERIFY(!image.isNull());
        QCOMPARE(image.size(), QSize(side, side));

        const QRgb got = image.pixel(4, 4);
        const QString detail = QStringLiteral("color #%1 -> #%2")
                                   .arg(color, 8, 16, QLatin1Char('0'))
                                   .arg(got, 8, 16, QLatin1Char('0'));
        QVERIFY2(qAbs(qRed(got) - qRed(color)) <= 4, qPrintable(detail));
        QVERIFY2(qAbs(qGreen(got) - qGreen(color)) <= 4, qPrintable(detail));
        QVERIFY2(qAbs(qBlue(got) - qBlue(color)) <= 4, qPrintable(detail));
    }

    QVERIFY(lanrdp::nv12ToArgb32(nullptr, 8, 8, 8).isNull());
}

void TestColorConvert::parallelFullSizeMatchesReference()
{
    // 尺寸取奇数且明显超过并行阈值（80 万像素）：
    // 奇高会让最后一块落到 clamp 边界上，正好守住「按行切块」最容易切错的地方。
    const int        width   = 1921;
    const int        height  = 1121;
    const int        yStride = 1924;   // 故意不等于 width，顺带守住跨行偏移
    const QByteArray nv12    = makeNv12(yStride, height);
    const auto      *src     = reinterpret_cast<const uchar *>(nv12.constData());

    const QImage expected = referenceNv12ToArgb32(src, yStride, width, height);

    // 连转多轮：既查切块正确，也查池子的状态没有被上一轮污染。
    for (int round = 1; round <= 3; ++round) {
        const QImage actual = lanrdp::nv12ToArgb32(src, yStride, width, height);
        QVERIFY2(!actual.isNull(), "转换返回了空图");
        QCOMPARE(actual.size(), expected.size());

        // 逐行报告而不是整图比较：这条用例守的是「某一段行没写对」，
        // 只说「不一致」无法定位。
        for (int y = 0; y < height; ++y) {
            if (std::memcmp(actual.scanLine(y), expected.scanLine(y),
                            static_cast<size_t>(width) * 4) != 0) {
                QFAIL(qPrintable(QStringLiteral("第 %1 轮第 %2 行与串行结果不一致").arg(round).arg(y)));
            }
        }
    }
}

void TestColorConvert::concurrentConversionsStayCorrect()
{
    // 一控多时每格一个解码线程，转换是真的会同时发生的。
    // 并行池若是全局共享，两个调用会互相覆盖任务上下文 —— 这条用例守的就是这个。
    const int        width   = 1024;
    const int        height  = 1024;
    const int        yStride = 1024;
    const QByteArray nv12    = makeNv12(yStride, height);
    const auto      *src     = reinterpret_cast<const uchar *>(nv12.constData());

    const QImage expected = referenceNv12ToArgb32(src, yStride, width, height);

    auto worker = [&](int rounds, bool *ok) {
        for (int i = 0; i < rounds; ++i) {
            const QImage actual = lanrdp::nv12ToArgb32(src, yStride, width, height);
            if (actual.isNull()) {
                *ok = false;
                return;
            }
            for (int y = 0; y < height; ++y) {
                if (std::memcmp(actual.scanLine(y), expected.scanLine(y),
                                static_cast<size_t>(width) * 4) != 0) {
                    *ok = false;
                    return;
                }
            }
        }
    };

    bool okA = true;
    bool okB = true;
    std::thread first(worker, 20, &okA);
    std::thread second(worker, 20, &okB);
    first.join();
    second.join();

    QVERIFY2(okA, "一路并发转换的结果与串行不一致");
    QVERIFY2(okB, "另一路并发转换的结果与串行不一致");
}

// ---------------------------------------------------------------------------
// nv12ToArgb32Scaled
// ---------------------------------------------------------------------------

void TestColorConvert::scaledConversionFitsRequestedBox()
{
    // 1920x1080 塞进 480x360 的框：等比因子取较小的那个 = 480/1920 = 0.25，
    // 于是输出 480x270（高度跟着比例走，不是把框填满到 360）
    const QByteArray src  = makeBgra(1920, 1080, solid(1920, 1080, qRgb(30, 60, 90)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 1920 * 4, 1920, 1080);
    QVERIFY(!nv12.isEmpty());

    const QImage image = lanrdp::nv12ToArgb32Scaled(
        reinterpret_cast<const uchar *>(nv12.constData()), 1920, 1920, 1080, 480, 360);
    QVERIFY(!image.isNull());
    QCOMPARE(image.size(), QSize(480, 270));
}

void TestColorConvert::scaledConversionKeepsAspectRatio()
{
    // 高比宽更受限时，宽也不能超出框：1920x1080 -> 500x500 的框 => 500x281
    const QByteArray src  = makeBgra(1920, 1080, solid(1920, 1080, qRgb(200, 100, 50)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 1920 * 4, 1920, 1080);

    const QImage image = lanrdp::nv12ToArgb32Scaled(
        reinterpret_cast<const uchar *>(nv12.constData()), 1920, 1920, 1080, 500, 500);
    QVERIFY(!image.isNull());

    QVERIFY2(image.width() <= 500 && image.height() <= 500, "输出必须完全落在框内");

    // 宽高比必须与源一致（只允许四舍五入带来的极小偏差）——
    // 渲染器的 mapToNormalized 走 scaledTargetRect，靠的就是「等比」这一前提
    const double srcRatio = 1920.0 / 1080.0;
    const double dstRatio = double(image.width()) / double(image.height());
    QVERIFY2(qAbs(srcRatio - dstRatio) < 0.01,
             qPrintable(QStringLiteral("ratio %1 vs %2").arg(srcRatio).arg(dstRatio)));
}

void TestColorConvert::scaledConversionNeverUpscales()
{
    // 目标框比源大得多时不做放大（放大交给 QPainter，别白烧一次内存写）
    const QByteArray src  = makeBgra(320, 240, solid(320, 240, qRgb(10, 20, 30)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 320 * 4, 320, 240);

    const QImage image = lanrdp::nv12ToArgb32Scaled(
        reinterpret_cast<const uchar *>(nv12.constData()), 320, 320, 240, 3840, 2160);
    QVERIFY(!image.isNull());
    QCOMPARE(image.size(), QSize(320, 240));
}

void TestColorConvert::scaledConversionSamplesSourceRegion()
{
    // 8x8：左半红、右半蓝。缩到 8x2 -> 2x2 时，左列必取到红、右列必取到蓝
    QVector<QRgb> pixels(8 * 8);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            pixels[y * 8 + x] = (x < 4) ? qRgb(255, 0, 0) : qRgb(0, 0, 255);

    const QByteArray src  = makeBgra(8, 8, pixels);
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 8 * 4, 8, 8);

    const QImage image = lanrdp::nv12ToArgb32Scaled(
        reinterpret_cast<const uchar *>(nv12.constData()), 8, 8, 8, 2, 2);
    QVERIFY(!image.isNull());
    QCOMPARE(image.size(), QSize(2, 2));

    const QRgb left  = image.pixel(0, 0);
    const QRgb right = image.pixel(1, 0);
    QVERIFY2(qRed(left) > 200 && qBlue(left) < 60,
             qPrintable(QStringLiteral("left not red: #%1").arg(left, 8, 16, QLatin1Char('0'))));
    QVERIFY2(qBlue(right) > 200 && qRed(right) < 60,
             qPrintable(QStringLiteral("right not blue: #%1").arg(right, 8, 16, QLatin1Char('0'))));
}

void TestColorConvert::scaledConversionFallsBackOnDegenerateBox()
{
    const QByteArray src  = makeBgra(8, 8, solid(8, 8, qRgb(120, 130, 140)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 8 * 4, 8, 8);
    const auto         p  = reinterpret_cast<const uchar *>(nv12.constData());

    // 目标框被压到 0/负 -> 回退原尺寸，绝不返回空图（否则画面会整块消失）
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 8, 8, 8, 0, 0).size(), QSize(8, 8));
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 8, 8, 8, -5, 20).size(), QSize(8, 8));

    // 源本身非法 -> 空图（与 nv12ToArgb32 口径一致）
    QVERIFY(lanrdp::nv12ToArgb32Scaled(nullptr, 8, 8, 8, 4, 4).isNull());
    QVERIFY(lanrdp::nv12ToArgb32Scaled(p, 8, 0, 8, 4, 4).isNull());
    QVERIFY(lanrdp::nv12ToArgb32Scaled(p, 4, 8, 8, 4, 4).isNull());  // stride 小于一行
}

void TestColorConvert::scaledConversionSkipsWhenNotWorthIt()
{
    // 收益守卫的**边界**：box 平均要给每个输出像素额外交「4 次取样 + 乘倒数」的开销。
    // 2026-11-01 重测（映射表预计算已生效，40 次平均、Release 口径）：
    // 面积比 1/4 上缩放比全尺寸快 1.13x（1440p）/ 1.29x（4K），1/9 上快 2.3x
    // ⇒ 阈值放宽到 1/4，守卫取 `dstArea * 4 > srcArea` 就退回全尺寸。
    // 1/4 以上没测，所以不越界。
    //
    // ⚠️ 这条用例的价值在**卡住阈值本身**。旧值是 1/9，依据是「1/4 慢一倍」那张表 ——
    // 那是映射表预计算之前的产物，方向反了。放宽的直接收益是面积比 (1/9, 1/4] 的多格
    // 不再落到「解码不缩 + 绘制也不平滑」的最近邻档。
    const QByteArray src  = makeBgra(320, 240, solid(320, 240, qRgb(90, 140, 190)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 320 * 4, 320, 240);
    const auto p = reinterpret_cast<const uchar *>(nv12.constData());

    // 面积比 0.88（轻微缩小）-> 不缩，返回原尺寸
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 320, 320, 240, 300, 226).size(), QSize(320, 240));

    // **面积比恰好 1/4**（160x120，= 1/2 线性尺寸）-> 缩（`<=` 含等号）
    // —— 旧守卫写 `> 9 * srcArea` 时这一点会退回全尺寸
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 320, 320, 240, 160, 120).size(), QSize(160, 120));

    // 面积比 1/7.1（120x90，阈值之内）-> 缩
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 320, 320, 240, 120, 90).size(), QSize(120, 90));

    // 面积比 1/16（80x60，明显值得）-> 缩
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 320, 320, 240, 80, 60).size(), QSize(80, 60));
}

void TestColorConvert::scaledConversionThresholdBoundaryIsInclusive()
{
    // 阈值是「面积比 ≤ 1/4 就缩」，所以**恰好 1/4** 必须缩。
    // 用 240x240 → 120x120（= 1/4 面积，整数无取整误差）卡死这条边界。
    const QByteArray src  = makeBgra(240, 240, solid(240, 240, qRgb(200, 120, 40)));
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), 240 * 4, 240, 240);
    const auto p = reinterpret_cast<const uchar *>(nv12.constData());

    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 240, 240, 240, 120, 120).size(), QSize(120, 120));

    // 差一点点（121x121 -> 面积比 0.254 > 1/4）就该回退，说明边界是**卡在 1/4** 而不是更宽
    QCOMPARE(lanrdp::nv12ToArgb32Scaled(p, 240, 240, 240, 121, 121).size(), QSize(240, 240));
}

void TestColorConvert::scaledConversionParallelCoversEveryRow()
{
    // 输出面积刻意跨过并行阈值，确保走的是多线程分支。
    // 源做上下两个色块：某一段目的行没被任何线程写过，就会落成未初始化内容，
    // 与「上半红、下半蓝」的期望明显不同。
    const int     W = 1920;
    const int     H = 1080;
    QVector<QRgb> pixels(W * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            pixels[y * W + x] = (y < H / 2) ? qRgb(220, 30, 30) : qRgb(30, 30, 220);

    const QByteArray src = makeBgra(W, H, pixels);
    const QByteArray nv12 = lanrdp::bgraToNv12(
        reinterpret_cast<const uchar *>(src.constData()), W * 4, W, H);
    QVERIFY(!nv12.isEmpty());

    const QImage image = lanrdp::nv12ToArgb32Scaled(
        reinterpret_cast<const uchar *>(nv12.constData()), W, W, H, 1000, 560);
    QVERIFY(!image.isNull());
    // 前提守卫：面积不够就不会走并行，那样这条用例会静悄悄地什么也没测到
    QVERIFY2(image.width() * image.height() >= 200000, "输出面积太小，没有走并行分支");

    for (int y = 0; y < image.height(); ++y) {
        const QRgb c = image.pixel(image.width() / 2, y);
        const QString at = QStringLiteral("第 %1 行").arg(y);
        if (y < image.height() / 4) {
            QVERIFY2(qRed(c) > 180 && qBlue(c) < 80, qPrintable(at + QStringLiteral("上半区颜色不对")));
        } else if (y > image.height() * 3 / 4) {
            QVERIFY2(qBlue(c) > 180 && qRed(c) < 80, qPrintable(at + QStringLiteral("下半区颜色不对")));
        } else {
            // 色块交界带允许混色，但绝不能是没写过的全黑
            QVERIFY2(qRed(c) + qGreen(c) + qBlue(c) > 60, qPrintable(at + QStringLiteral("没有被写入")));
        }
    }
}

QTEST_GUILESS_MAIN(TestColorConvert)
#include "test_colorconvert.moc"
