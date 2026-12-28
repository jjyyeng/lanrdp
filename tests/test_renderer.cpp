#include <QtTest/QtTest>

#include <QFocusEvent>
#include <QImage>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenuBar>
#include <QMouseEvent>
#include <QSet>
#include <QSignalSpy>
#include <QVBoxLayout>
#include <QWheelEvent>

#include "viewer/ModifierKeyGuard.h"
#include "viewer/ScreenRenderer.h"

// 控制端画面渲染控件
class TestRenderer : public QObject
{
    Q_OBJECT

private slots:
    void scaledRectFitsAndKeepsAspect();
    void scaledRectLetterboxesWideWidget();
    void scaledRectHandlesDegenerateInput();
    // 缩小时**一律**平滑：这条钉住「不再有最近邻档」
    void shrinkIsNeverNearestNeighbour();
    void storesAndClearsFrame();
    // v11：对端开启隐私遮挡时整块画面盖黑 + 提示，且不叠远端光标
    void curtainMasksFrameAndHidesRemoteCursor();
    // 「点此操作对方电脑」只对有远端的格子有意义（本机预览格必须不显示）
    void hintOnlyForCellsWithRemote();
    void pressOnHintRequestsEnableOnlyWhenHintShown();
    // 解码端把帧等比缩小后，归一化坐标映射必须不变
    void normalizedMappingIsScaleInvariant();

    // ---- 按下集合与补发（远端卡键）----
    // 「按住键 → 打断 → 抬起仍要发出」这条链是本组用例的核心。
    void pressAndReleaseAreSymmetric();
    void releaseAllPressedEmitsEveryPressedKey();
    void releaseAllPressedIsIdempotent();
    // 关开关 = 补发；且之后不再采集
    void disablingInputReleasesPressedKeys();
    // ⚠️ 失焦**不**补发（点悬浮条会失焦，误松键）
    void losingFocusDoesNotReleasePressedKeys();
    // 但本窗口失去激活（按 Win 唤出本机开始菜单 / Alt+Tab 切走）时，抬起会被系统送到
    // 别的窗口，本控件永远收不到 ⇒ 必须补发，否则远端 Win 永久按下（再按 D 变成 Win+D）
    void activationLossReleasesPressedKeys();
    // 按住期间 NumLock 被切：release 映射成主键盘码，按 vk 记账不命中 ⇒ 抬起被吞
    void releaseAfterNumLockToggleStillReleases();
    // 未映射键（vk == 0）：首次按下冒泡给上层，长按重复也必须冒泡 —— 否则同一次按键前后不一致
    void unmappedKeyAutoRepeatBubblesLikeFirstPress();
    // 长按重复：按下等 500 ms 后由本控件定时器持续发重复 KeyDown，松开 / 补发抬起即停
    void holdingKeyRepeatsUntilReleased();
    // 修饰键（Win / Ctrl / Alt / Shift）长按不连发：真实键盘无重复；Win 连发会让远端开始菜单乱弹
    void modifierKeysDoNotRepeat();
    // K-1：钩子转发的 raw-key 入口（Win）—— 与 Qt 路径共享记账 / 门控 / 不连发 / 补发抬起
    void rawWinKeySinglePressAndRelease();
    void rawWinKeyDoesNotRepeat();
    void rawWinKeyRespectsGateAndFinishingOnDisable();
    void rawWinKeysLeftAndRightIndependent();
    // K-1 真机（12-28）：Win+L 仍锁本机（系统安全键，钩子拦不住）⇒ Win 被捕获
    // 按住期间 L 不得转发给远端，避免被控端也被锁；非 Win 按住时 L 照常转发。
    void rawWinSuppressesLForwardingWhileWinHeld();
    // Windows 自动重复会先补发 isAutoRepeat 的 KeyRelease：不得当成松手掐断连发
    void autoRepeatReleaseDoesNotStopKeyRepeat();
    void disablingInputStopsKeyRepeat();
    // 左右 Ctrl 共用 VK 0x11：靠扩展位分开记账，否则松开一个会把另一个也当成松开
    void leftAndRightCtrlDoNotInterfere();
    // 右侧修饰键必须带上扩展位发出去（否则被控端收到的是左边那个）
    void rightSideModifiersCarryExtendedFlag();
    // 按键 / 滚轮载荷要带最后一次坐标
    void buttonAndWheelCarryLastPosition();
    // Alt 必须交给远端，不能被本机菜单栏截走：截走则远端 Alt 卡住、本机键盘断流
    void altIsRelayedToRemoteNotSwallowedLocally();
    void altIsNotRelayedWhenFocusIsOutsideThePicture();
    void focusComesBackAfterMenuBarStealsIt();
};

void TestRenderer::scaledRectFitsAndKeepsAspect()
{
    // 1920x1080 放进 960x600：缩放系数 0.5 -> 960x540，垂直居中偏上留 30px
    const QRect target = lanrdp::ScreenRenderer::scaledTargetRect(QSize(1920, 1080), QSize(960, 600));
    QCOMPARE(target.size(), QSize(960, 540));
    QCOMPARE(target.left(), 0);
    QCOMPARE(target.top(), 30);
}

void TestRenderer::scaledRectLetterboxesWideWidget()
{
    // 100x200 放进 400x200：缩放系数 1 -> 原尺寸，水平居中
    const QRect target = lanrdp::ScreenRenderer::scaledTargetRect(QSize(100, 200), QSize(400, 200));
    QCOMPARE(target.size(), QSize(100, 200));
    QCOMPARE(target.left(), 150);
    QCOMPARE(target.top(), 0);
}

void TestRenderer::scaledRectHandlesDegenerateInput()
{
    QVERIFY(lanrdp::ScreenRenderer::scaledTargetRect(QSize(0, 0), QSize(100, 100)).isNull());
    QVERIFY(lanrdp::ScreenRenderer::scaledTargetRect(QSize(10, 10), QSize(0, 0)).isNull());
}

// 缩小时**一律**平滑 —— 不允许再出现最近邻档。
//
// 最近邻会把汉字笔画断成碎块、1px 线断续（真机对比里差别最大的一档），所以绘制期
// 不再按缩放幅度做减法。这里用 1px 竖条纹缩到 0.47 倍来探：最近邻对每一目的像素
// 只取样一个源像素，输出必然是纯黑或纯白；平滑一定混出中间灰。
// 判据刻意不提具体算法，只问「有没有中间值」—— 将来换实现也照样成立。
void TestRenderer::shrinkIsNeverNearestNeighbour()
{
    lanrdp::ScreenRenderer renderer;
    renderer.setInputHintEnabled(false);   // 别让「点此操作对方电脑」盖在画面上
    // ⚠️ 控件的 minimumSize 是 320×240，再小的 resize 会被夹回去（画面随之按 2.5 倍放大）
    renderer.resize(360, 270);

    QImage frame(768, 576, QImage::Format_ARGB32);   // 4:3，缩到 0.469 倍正好铺满
    for (int y = 0; y < frame.height(); ++y) {
        for (int x = 0; x < frame.width(); ++x)
            frame.setPixel(x, y, (x % 2) ? qRgb(255, 255, 255) : qRgb(0, 0, 0));
    }
    renderer.setFrame(frame);

    QImage canvas(360, 270, QImage::Format_ARGB32);
    canvas.fill(Qt::transparent);
    renderer.render(&canvas);

    // 只取内部区域：最外几圈可能叠了控件描边，且缩放边缘本来就会混色。
    bool sawIntermediate = false;
    for (int y = 4; y < canvas.height() - 4 && !sawIntermediate; ++y) {
        for (int x = 4; x < canvas.width() - 4; ++x) {
            const int gray = qGray(canvas.pixel(x, y));
            if (gray > 16 && gray < 239) {
                sawIntermediate = true;
                break;
            }
        }
    }
    QVERIFY2(sawIntermediate, "缩小应走平滑；只出纯黑白说明退回了最近邻");
}

void TestRenderer::storesAndClearsFrame()
{
    lanrdp::ScreenRenderer renderer;
    QVERIFY(!renderer.hasFrame());
    QVERIFY(renderer.frameSize().isEmpty());

    QImage image(64, 48, QImage::Format_ARGB32);
    image.fill(Qt::green);
    renderer.setFrame(image);

    QVERIFY(renderer.hasFrame());
    QCOMPARE(renderer.frameSize(), QSize(64, 48));

    renderer.resize(200, 200);
    renderer.setSmoothScaling(false);
    QVERIFY(!renderer.smoothScaling());
    renderer.repaint();  // 触发 paintEvent，不应崩溃
    QCOMPARE(renderer.frameSize(), QSize(64, 48));

    renderer.clear();
    QVERIFY(!renderer.hasFrame());
    renderer.repaint();
}

void TestRenderer::curtainMasksFrameAndHidesRemoteCursor()
{
    lanrdp::ScreenRenderer renderer;
    renderer.setInputHintEnabled(false);
    renderer.resize(360, 270);

    QImage frame(360, 270, QImage::Format_ARGB32);
    frame.fill(Qt::green);
    renderer.setFrame(frame);

    // 远端光标（红色 8×8，放画面正中）：遮挡前应该能看到
    QImage cursor(8, 8, QImage::Format_ARGB32);
    cursor.fill(Qt::red);
    renderer.setRemoteCursorShape(cursor, 65535 * 8 / 360, 65535 * 8 / 270);
    renderer.setRemoteCursorPos(true, 32768, 32768);
    QVERIFY(renderer.remoteCursorVisible());

    auto hasRed = [](const QImage &img) {
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x)
                if (qRed(img.pixel(x, y)) > 200 && qGreen(img.pixel(x, y)) < 60)
                    return true;
        return false;
    };
    auto hasWarmText = [](const QImage &img) {
        // 提示文案用 QColor(235, 205, 130)：扫偏黄像素即可
        for (int y = 0; y < img.height(); ++y)
            for (int x = 0; x < img.width(); ++x) {
                const QRgb p = img.pixel(x, y);
                if (qRed(p) > 150 && qGreen(p) > 120 && qBlue(p) < 160
                    && qRed(p) > qBlue(p) + 20)
                    return true;
            }
        return false;
    };

    QImage before(360, 270, QImage::Format_ARGB32);
    before.fill(Qt::transparent);
    renderer.render(&before);
    QVERIFY2(hasRed(before), "未遮挡时远端光标应该画出来");

    renderer.setCurtained(true);
    QVERIFY(renderer.isCurtained());

    QImage covered(360, 270, QImage::Format_ARGB32);
    covered.fill(Qt::transparent);
    renderer.render(&covered);
    // 画面区域被纯黑盖住（角落原来一定是绿色）
    QCOMPARE(covered.pixelColor(4, 4), QColor(0, 0, 0));
    QCOMPARE(covered.pixelColor(355, 4), QColor(0, 0, 0));
    QVERIFY2(!hasRed(covered), "遮挡期间不该叠远端光标");
    QVERIFY2(hasWarmText(covered), "遮挡遮罩上必须有「对方已开启隐私遮挡」提示文字");

    renderer.setCurtained(false);
    QVERIFY(!renderer.isCurtained());
    QImage again(360, 270, QImage::Format_ARGB32);
    again.fill(Qt::transparent);
    renderer.render(&again);
    QCOMPARE(again.pixelColor(4, 4), QColor(Qt::green));
    QVERIFY2(hasRed(again), "解除遮挡后远端光标恢复显示");
}

void TestRenderer::normalizedMappingIsScaleInvariant()
{
    // 解码端会把帧**等比缩小**后再交给渲染器（省掉写全尺寸 ARGB32 的内存带宽）。
    // mapToNormalized 内部走 scaledTargetRect（纯比例计算），所以只要缩放在数学上等比，
    // 归一化坐标就与「未缩小的原始帧」完全一致 —— 否则鼠标落点会漂。
    const QSize widget(1280, 720);
    const QSize original(3840, 2160);
    const QSize halves(1920, 1080);   // 1/2
    const QSize thirds(1280, 720);    // 1/3

    const QRect base = lanrdp::ScreenRenderer::scaledTargetRect(original, widget);
    QCOMPARE(lanrdp::ScreenRenderer::scaledTargetRect(halves, widget), base);
    QCOMPARE(lanrdp::ScreenRenderer::scaledTargetRect(thirds, widget), base);

    const QPoint probes[] = {QPoint(0, 0), QPoint(640, 360), QPoint(1279, 719), QPoint(100, 500)};
    for (const QPoint &p : probes) {
        quint16 ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;
        QVERIFY(lanrdp::ScreenRenderer::mapToNormalized(p, original, widget, &ax, &ay));
        QVERIFY(lanrdp::ScreenRenderer::mapToNormalized(p, halves, widget, &bx, &by));
        QVERIFY(lanrdp::ScreenRenderer::mapToNormalized(p, thirds, widget, &cx, &cy));
        QCOMPARE(bx, ax);
        QCOMPARE(by, ay);
        QCOMPARE(cx, ax);
        QCOMPARE(cy, ay);
    }
}

namespace {

// 造一个「有画面 + 已启用键鼠」的渲染控件，并让它有确定的尺寸。
void primeRenderer(lanrdp::ScreenRenderer &renderer)
{
    QImage image(1920, 1080, QImage::Format_ARGB32);
    image.fill(Qt::darkGray);
    renderer.setFrame(image);
    renderer.resize(960, 540);   // 正好 1:2，画面铺满整块控件
    renderer.setInputEnabled(true);
}

} // namespace

void TestRenderer::pressAndReleaseAreSymmetric()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);
    QSignalSpy buttons(&renderer, &lanrdp::ScreenRenderer::mouseButtonChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    QKeyEvent release(QEvent::KeyRelease, Qt::Key_A, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    QCoreApplication::sendEvent(&renderer, &release);

    QCOMPARE(keys.count(), 2);
    QCOMPARE(keys.at(0).at(1).toBool(), true);
    QCOMPARE(keys.at(1).at(1).toBool(), false);

    // Qt 6 的新构造函数要求同时给 local 与 global 位置（旧的重载已弃用）。
    QMouseEvent mPress(QEvent::MouseButtonPress, QPointF(100, 100), QPointF(100, 100),
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent mRelease(QEvent::MouseButtonRelease, QPointF(100, 100), QPointF(100, 100),
                         Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &mPress);
    QCoreApplication::sendEvent(&renderer, &mRelease);

    QCOMPARE(buttons.count(), 2);
    QCOMPARE(buttons.at(0).at(1).toBool(), true);
    QCOMPARE(buttons.at(1).at(1).toBool(), false);
}

void TestRenderer::releaseAllPressedEmitsEveryPressedKey()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);
    QSignalSpy buttons(&renderer, &lanrdp::ScreenRenderer::mouseButtonChanged);

    // 按住两个键 + 一个鼠标键（模拟用户正按着 Ctrl+Shift 拖拽）
    QKeyEvent ctrlPress(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier);
    QKeyEvent shiftPress(QEvent::KeyPress, Qt::Key_Shift, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &ctrlPress);
    QCoreApplication::sendEvent(&renderer, &shiftPress);

    QMouseEvent mPress(QEvent::MouseButtonPress, QPointF(10, 10), QPointF(10, 10),
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &mPress);

    keys.clear();
    buttons.clear();

    renderer.releaseAllPressed();

    // 必须每个都补一次**抬起**
    QCOMPARE(keys.count(), 2);
    QCOMPARE(buttons.count(), 1);
    for (int i = 0; i < keys.count(); ++i)
        QCOMPARE(keys.at(i).at(1).toBool(), false);
    QCOMPARE(buttons.at(0).at(1).toBool(), false);

    // 抬起的是刚才按下的那些键（Ctrl / Shift）
    QSet<int> releasedVks;
    for (int i = 0; i < keys.count(); ++i)
        releasedVks.insert(keys.at(i).at(0).toInt());
    QCOMPARE(releasedVks.size(), 2);
}

void TestRenderer::releaseAfterNumLockToggleStillReleases()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    // 按下小键盘 5：KeypadModifier 在 ⇒ 映射成 VK_NUMPAD5(0x65)
    QKeyEvent press(QEvent::KeyPress, Qt::Key_5, Qt::KeypadModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x65);
    QCOMPARE(keys.at(0).at(1).toBool(), true);

    keys.clear();

    // 按住期间 NumLock 被切换：release 时 KeypadModifier 消失 ⇒ 映射成 '5'(0x35)。
    // 按 vk 记账不命中，但这次抬起**必须**照样发出去（发的是按下时的那个 vk），
    // 否则远端那个键永久按下 —— 用户视角就是「键盘坏了」。
    QKeyEvent release(QEvent::KeyRelease, Qt::Key_5, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &release);

    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x65);
    QCOMPARE(keys.at(0).at(1).toBool(), false);
}

// 未映射键（vk == 0，例如 Qt::Key_unknown）的**首次按下**一直是冒泡给上层的
// （留着做本地快捷键）。但它的长按重复以前被静默吞掉 —— 于是同一颗键前后不一致：
// 上层看到「按下」，重复却拿不到。修法是把 vk == 0 的判断提到 autoRepeat 之前。
void TestRenderer::unmappedKeyAutoRepeatBubblesLikeFirstPress()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent first(QEvent::KeyPress, Qt::Key_unknown, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &first);
    QVERIFY2(!first.isAccepted(), "未映射键的首次按下应当冒泡，不往上吞");

    // 同一颗键的长按重复：必须与首次按下走同一条路
    QKeyEvent repeat(QEvent::KeyPress, Qt::Key_unknown, Qt::NoModifier, QString(), true);
    QVERIFY2(repeat.isAutoRepeat(), "构造出来的应当是 autoRepeat 事件");
    QCoreApplication::sendEvent(&renderer, &repeat);
    QVERIFY2(!repeat.isAccepted(), "未映射键的长按重复也要冒泡（不得与首次按下不一致）");

    // 未映射键没有 VK 可发，全程不该产生任何远程按键
    QCOMPARE(keys.count(), 0);
}

// 长按重复：按下后等起始延迟（500 ms），之后由本控件自己的定时器按 ~33 ms 间隔
// 连发重复 KeyDown，直到抬起。不依赖系统 autoRepeat 事件（各端 / 键盘设置下
// 是否送达、多快都不一致），所以系统 autoRepeat 按下事件一律吞掉不转发。
void TestRenderer::holdingKeyRepeatsUntilReleased()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    // 没见过按下就来的系统重复：不凭空造连发（事件仍就地吞掉）
    QKeyEvent stray(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, QString(), true);
    QCoreApplication::sendEvent(&renderer, &stray);
    QVERIFY2(stray.isAccepted(), "已映射键的重复按下不该冒泡给上层");
    QCOMPARE(keys.count(), 0);

    // 首次按下：立刻只发一次，起始延迟内不连发
    QKeyEvent press(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(1).toBool(), true);

    // 系统 autoRepeat 事件不直接转发（连发由定时器统一产生，避免双倍速率）
    QKeyEvent repeat(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, QString(), true);
    QCoreApplication::sendEvent(&renderer, &repeat);
    QCOMPARE(keys.count(), 1);

    QTest::qWait(300);
    QCOMPARE(keys.count(), 1);

    // 过了起始延迟后持续连发，且每一帧都是 KeyDown（不是抬起）
    QTRY_VERIFY_WITH_TIMEOUT(keys.count() >= 2, 1200);
    const int afterFirstRepeat = keys.count();
    QTRY_VERIFY_WITH_TIMEOUT(keys.count() >= afterFirstRepeat + 3, 600);
    for (int i = 1; i < keys.count(); ++i) {
        QCOMPARE(keys.at(i).at(0).toInt(), 0x41);
        QCOMPARE(keys.at(i).at(1).toBool(), true);
    }

    // 松开：发抬起后立即停，不再连发
    QKeyEvent release(QEvent::KeyRelease, Qt::Key_A, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &release);
    QCOMPARE(keys.last().at(1).toBool(), false);
    const int atRelease = keys.count();
    QTest::qWait(150);
    QCOMPARE(keys.count(), atRelease);

    // 松开后再来系统重复：不发
    QCoreApplication::sendEvent(&renderer, &repeat);
    QCOMPARE(keys.count(), atRelease);
}

// 症状：真机长按只出 2 个字符（初始 + 500 ms 定时器首次重复一次就停）。
// Windows 桌面版 Qt 的自动重复会先补发 isAutoRepeat 的 KeyRelease 再发 KeyPress，
// 前者曾被当成真松手：销账、补发 KeyUp、停表，整轮长按恰好停在 ~510 ms。
void TestRenderer::autoRepeatReleaseDoesNotStopKeyRepeat()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_1, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    QCOMPARE(keys.count(), 1);

    QKeyEvent repeatRelease(QEvent::KeyRelease, Qt::Key_1, Qt::NoModifier, QString(), true);
    QVERIFY2(repeatRelease.isAutoRepeat(), "构造出来的应当是 autoRepeat 抬起");
    QCoreApplication::sendEvent(&renderer, &repeatRelease);
    QKeyEvent repeatPress(QEvent::KeyPress, Qt::Key_1, Qt::NoModifier, QString(), true);
    QCoreApplication::sendEvent(&renderer, &repeatPress);

    // 自动重复的抬起不得销账 / 发 KeyUp，后续定时连发必须继续
    QCOMPARE(keys.count(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(keys.count() >= 5, 1500);
    const int afterRepeat = keys.count();
    QTRY_VERIFY_WITH_TIMEOUT(keys.count() >= afterRepeat + 2, 500);
    for (int i = 1; i < keys.count(); ++i) {
        QCOMPARE(keys.at(i).at(0).toInt(), 0x31);
        QCOMPARE(keys.at(i).at(1).toBool(), true);
    }

    // 真正的松手仍停表，且补发唯一一次 KeyUp
    QKeyEvent release(QEvent::KeyRelease, Qt::Key_1, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &release);
    QCOMPARE(keys.last().at(0).toInt(), 0x31);
    QCOMPARE(keys.last().at(1).toBool(), false);
    const int atRelease = keys.count();
    QTest::qWait(150);
    QCOMPARE(keys.count(), atRelease);
}

// 按住期间关掉键鼠开关（补发抬起）必须同时停掉连发定时器 —— 否则关掉开关后
// 远端还会一直收到 KeyDown。
void TestRenderer::disablingInputStopsKeyRepeat()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_B, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    QTRY_VERIFY_WITH_TIMEOUT(keys.count() >= 2, 1200);   // 等第一次连发

    renderer.setInputEnabled(false);   // 内部补发 KeyUp 并停表
    QCOMPARE(keys.last().at(0).toInt(), 0x42);
    QCOMPARE(keys.last().at(1).toBool(), false);
    const int atDisable = keys.count();
    QTest::qWait(200);
    QCOMPARE(keys.count(), atDisable);
}

// 真机 2026-12-25：按住左 Win 1.9 s 被连发 30 次 Win 按下，被控端开始菜单乱弹。
// 修饰键（Win / Ctrl / Alt / Shift）长按本就没有自动重复，一律不进连发定时器。
void TestRenderer::modifierKeysDoNotRepeat()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    // 左 Win：真机 nativeScanCode 带 0xE0（E0 5B），仍应映射成 VK_LWIN 0x5B
    QKeyEvent winPress(QEvent::KeyPress, Qt::Key_Meta, Qt::MetaModifier, 0xE05B, 0x5B, 0);
    QCoreApplication::sendEvent(&renderer, &winPress);
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5B);

    QTest::qWait(700);   // 超过 500 ms 起始延迟，也不能出现重复 KeyDown
    QCOMPARE(keys.count(), 1);

    QKeyEvent winRelease(QEvent::KeyRelease, Qt::Key_Meta, Qt::NoModifier, 0xE05B, 0x5B, 0);
    QCoreApplication::sendEvent(&renderer, &winRelease);
    QCOMPARE(keys.count(), 2);
    QCOMPARE(keys.last().at(1).toBool(), false);

    // Ctrl 同理：按下只发一次，等过起始延迟也没有重复
    keys.clear();
    QKeyEvent ctrlPress(QEvent::KeyPress, Qt::Key_Control, Qt::ControlModifier);
    QCoreApplication::sendEvent(&renderer, &ctrlPress);
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x11);
    QTest::qWait(700);
    QCOMPARE(keys.count(), 1);
    QKeyEvent ctrlRelease(QEvent::KeyRelease, Qt::Key_Control, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &ctrlRelease);

    // 松开修饰键后普通键照常连发（连发机制本身没被关掉）
    keys.clear();
    QKeyEvent aPress(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &aPress);
    QTRY_VERIFY_WITH_TIMEOUT(keys.count() >= 2, 1200);
}

// K-1：低级键盘钩子吞掉 Win 后由 raw-key 入口转发。行为必须与普通按键一致：
// 左右 Win 按 0x5B / 0x5C + 扩展位发；抬起要销账；没记过的抬起忽略。
void TestRenderer::rawWinKeySinglePressAndRelease()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QVERIFY(renderer.handleRawKey(0x5B, true, true));
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5B);
    QCOMPARE(keys.at(0).at(1).toBool(), true);
    QCOMPARE(keys.at(0).at(2).toBool(), true);

    QVERIFY(renderer.handleRawKey(0x5B, true, false));
    QCOMPARE(keys.count(), 2);
    QCOMPARE(keys.at(1).at(0).toInt(), 0x5B);
    QCOMPARE(keys.at(1).at(1).toBool(), false);

    // 没记过的抬起：忽略，不凭空造事件
    QVERIFY(!renderer.handleRawKey(0x5C, true, false));
    QCOMPARE(keys.count(), 2);

    // 右 Win 走 0x5C（不是 0x5B + 扩展位）
    QVERIFY(renderer.handleRawKey(0x5C, true, true));
    QCOMPARE(keys.count(), 3);
    QCOMPARE(keys.at(2).at(0).toInt(), 0x5C);
    QCOMPARE(keys.at(2).at(1).toBool(), true);
    QVERIFY(renderer.handleRawKey(0x5C, true, false));
    QCOMPARE(keys.count(), 4);
    QCOMPARE(keys.at(3).at(1).toBool(), false);
}

// Win 是修饰键：经 raw-key 入口同样不进连发定时器（长按静默，只发一次按下）。
void TestRenderer::rawWinKeyDoesNotRepeat()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QVERIFY(renderer.handleRawKey(0x5B, true, true));
    QTest::qWait(700);   // 超过 500 ms 起始延迟，也不能出现重复 KeyDown
    QCOMPARE(keys.count(), 1);

    QVERIFY(renderer.handleRawKey(0x5B, true, false));
    QCOMPARE(keys.count(), 2);
    QCOMPARE(keys.at(1).at(1).toBool(), false);
}

// 门控与补发：关着键鼠时按下不转发；按住 Win 时关开关要补发抬起（否则远端 Win 卡死）；
// 关开关后的物理抬起经 raw-key 进来也只会被忽略（集合已清空，不会重复发）。
void TestRenderer::rawWinKeyRespectsGateAndFinishingOnDisable()
{
    lanrdp::ScreenRenderer renderer;
    renderer.resize(960, 540);
    renderer.setInputEnabled(false);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QVERIFY(!renderer.handleRawKey(0x5B, true, true));
    QCOMPARE(keys.count(), 0);

    renderer.setInputEnabled(true);
    QVERIFY(renderer.handleRawKey(0x5B, true, true));
    QCOMPARE(keys.count(), 1);
    keys.clear();

    renderer.setInputEnabled(false);   // 内部 releaseAllPressed 补发 Win 抬起
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5B);
    QCOMPARE(keys.at(0).at(1).toBool(), false);
    QCOMPARE(keys.at(0).at(2).toBool(), true);

    // 物理抬起姗姗来迟：集合里已经没有它，忽略（不重复发抬起）
    QVERIFY(!renderer.handleRawKey(0x5B, true, false));
    QCOMPARE(keys.count(), 1);
}

// 左右 Win 的账互相独立：同时按住再松开其中一个，另一个仍在集合里，releaseAll 才补发它。
void TestRenderer::rawWinKeysLeftAndRightIndependent()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QVERIFY(renderer.handleRawKey(0x5B, true, true));
    QVERIFY(renderer.handleRawKey(0x5C, true, true));
    QCOMPARE(keys.count(), 2);

    QVERIFY(renderer.handleRawKey(0x5B, true, false));
    QCOMPARE(keys.count(), 3);

    renderer.releaseAllPressed();
    QCOMPARE(keys.count(), 4);
    QCOMPARE(keys.last().at(0).toInt(), 0x5C);
    QCOMPARE(keys.last().at(1).toBool(), false);
}

// Win+L = 只锁本机、不误锁远端：Win 被捕获按住时按 L，L 按下 / 抬起都不外发；
// 松开 Win 后 L 恢复正常转发（且不会带着「按下没记过」的残账）。
void TestRenderer::rawWinSuppressesLForwardingWhileWinHeld()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);
    auto sendL = [&renderer](bool press) {
        QKeyEvent ev(press ? QEvent::KeyPress : QEvent::KeyRelease, Qt::Key_L, Qt::NoModifier);
        QCoreApplication::sendEvent(&renderer, &ev);
    };

    // 基线：没按 Win 时 L 正常转发
    sendL(true);
    sendL(false);
    QCOMPARE(keys.count(), 2);
    keys.clear();

    // 左 Win 被捕获按住 → L 按下 / 抬起全部不外发
    QVERIFY(renderer.handleRawKey(0x5B, true, true));
    QCOMPARE(keys.count(), 1);
    keys.clear();
    sendL(true);
    sendL(false);
    QCOMPARE(keys.count(), 0);

    // 松开 Win：补发 Win 抬起，L 恢复转发
    QVERIFY(renderer.handleRawKey(0x5B, true, false));
    QCOMPARE(keys.count(), 1);
    keys.clear();
    sendL(true);
    sendL(false);
    QCOMPARE(keys.count(), 2);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x4C);
    QCOMPARE(keys.at(0).at(1).toBool(), true);
    QCOMPARE(keys.at(1).at(1).toBool(), false);
    keys.clear();

    // 右 Win 同样吞 L；且「按住 Win 时关开关 / 失焦」补发抬起后 L 不再被吞
    QVERIFY(renderer.handleRawKey(0x5C, true, true));
    keys.clear();
    sendL(true);
    QCOMPARE(keys.count(), 0);
    renderer.releaseAllPressed();   // 补发右 Win 抬起
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5C);
    QCOMPARE(keys.at(0).at(1).toBool(), false);
    keys.clear();
    sendL(true);
    sendL(false);
    QCOMPARE(keys.count(), 2);

    // L 先被按住、再按 Win：L 的那笔按下已在账上，抬起仍要外发（不能把远端 L 卡住）
    keys.clear();
    sendL(true);   // 先按住 L（此时没按 Win，正常记账并外发）
    QCOMPARE(keys.count(), 1);
    QVERIFY(renderer.handleRawKey(0x5B, true, true));
    keys.clear();
    sendL(false);  // 再抬 L：Win 虽按住，但 L 已在账上，必须外发
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x4C);
    QCOMPARE(keys.at(0).at(1).toBool(), false);
}

void TestRenderer::releaseAllPressedIsIdempotent()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    keys.clear();

    renderer.releaseAllPressed();
    QCOMPARE(keys.count(), 1);

    // 第二次（集合已空）应当是 no-op
    renderer.releaseAllPressed();
    QCOMPARE(keys.count(), 1);
}

void TestRenderer::disablingInputReleasesPressedKeys()
{
    // 症状：按住 Ctrl 时关掉「启用远程键鼠控制」⇒ 远端那个键**永久按下**。
    // 修法：`setInputEnabled(false)` 内部自己补发全部抬起（责任收在一处，
    // 「谁关的开关」都不必记得补）。
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(1).toBool(), true);

    keys.clear();
    renderer.setInputEnabled(false);

    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(1).toBool(), false);

    // 再开回来时集合是干净的（不该凭空再补一次抬起）
    keys.clear();
    renderer.setInputEnabled(true);
    QCOMPARE(keys.count(), 0);
}

void TestRenderer::losingFocusDoesNotReleasePressedKeys()
{
    // ⚠️ 这是最容易改错的一处：Qt 里**点一下悬浮条**就会让画面控件失焦，
    // 如果失焦时补发抬起，用户**正常按住**的键会被莫名松掉。
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &press);
    keys.clear();

    QFocusEvent focusOut(QEvent::FocusOut, Qt::MouseFocusReason);
    QCoreApplication::sendEvent(&renderer, &focusOut);

    QVERIFY2(keys.count() == 0, "失焦不应补发抬起 —— 点悬浮条会失焦，那会误松用户正按住的键");

    // 集合仍然记着这个键，真正的打断（关开关）时才会补
    renderer.releaseAllPressed();
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(1).toBool(), false);
}

// 真机 2026-12-25：按一下 Win 后本机开始菜单抢走激活，Win 的 KeyRelease 送到开始菜单、
// 本控件收不到 ⇒ 被控端 Win 一直按着，之后按 D 变成 Win+D 显示桌面。
// 窗口失去激活时补发全部按下的键（含 Win）。
void TestRenderer::activationLossReleasesPressedKeys()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent winPress(QEvent::KeyPress, Qt::Key_Meta, Qt::MetaModifier, 0xE05B, 0x5B, 0);
    QCoreApplication::sendEvent(&renderer, &winPress);
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5B);
    QCOMPARE(keys.at(0).at(1).toBool(), true);
    keys.clear();

    // 本机开始菜单 / 另一个窗口抢走激活 ⇒ FocusOut(ActiveWindowFocusReason)
    QFocusEvent focusOut(QEvent::FocusOut, Qt::ActiveWindowFocusReason);
    QCoreApplication::sendEvent(&renderer, &focusOut);

    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5B);
    QCOMPARE(keys.at(0).at(1).toBool(), false);

    // 已补发过：集合清空，后续真正松手/再释放不重复发
    keys.clear();
    renderer.releaseAllPressed();
    QCOMPARE(keys.count(), 0);

    // 对照：窗口内点悬浮条那种失焦（MouseFocusReason）仍不补发
    QKeyEvent ctrlPress(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &ctrlPress);
    keys.clear();
    QFocusEvent barFocusOut(QEvent::FocusOut, Qt::MouseFocusReason);
    QCoreApplication::sendEvent(&renderer, &barFocusOut);
    QCOMPARE(keys.count(), 0);
}

void TestRenderer::leftAndRightCtrlDoNotInterfere()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    // 扫描码来自实测：左 Ctrl 0x1D、右 Ctrl 0xE01D（Qt 的 nativeScanCode() 带 0xE0 前缀）
    const QKeyEvent lDown(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier, 0x1D, 0x11, 0);
    const QKeyEvent rDown(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier, 0xE01D, 0x11, 0);
    QCoreApplication::sendEvent(&renderer, const_cast<QKeyEvent *>(&lDown));
    QCoreApplication::sendEvent(&renderer, const_cast<QKeyEvent *>(&rDown));
    QCOMPARE(keys.count(), 2);

    // 左 Ctrl 带扩展位 = 假，右 Ctrl = 真
    QCOMPARE(keys.at(0).at(2).toBool(), false);
    QCOMPARE(keys.at(1).at(2).toBool(), true);

    keys.clear();

    // 只松开左 Ctrl：右 Ctrl 必须仍在按下（只按 vk 记账时这条会失败）
    const QKeyEvent lUp(QEvent::KeyRelease, Qt::Key_Control, Qt::NoModifier, 0x1D, 0x11, 0);
    QCoreApplication::sendEvent(&renderer, const_cast<QKeyEvent *>(&lUp));
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x11);
    QCOMPARE(keys.at(0).at(1).toBool(), false);
    QCOMPARE(keys.at(0).at(2).toBool(), false);   // 抬起的是左边那个

    keys.clear();

    // 补发抬起时，剩下的右 Ctrl 必须带扩展位再抬一次
    renderer.releaseAllPressed();
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x11);
    QCOMPARE(keys.at(0).at(2).toBool(), true);
}

void TestRenderer::rightSideModifiersCarryExtendedFlag()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    QSignalSpy keys(&renderer, &lanrdp::ScreenRenderer::keyChanged);

    // 右 Alt：通用码 0x12 + 扩展位
    const QKeyEvent rAlt(QEvent::KeyPress, Qt::Key_Alt, Qt::NoModifier, 0xE038, 0x12, 0);
    QCoreApplication::sendEvent(&renderer, const_cast<QKeyEvent *>(&rAlt));
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x12);
    QCOMPARE(keys.at(0).at(2).toBool(), true);

    keys.clear();

    // 右 Win 换码（VK_RWIN 0x5C），不能靠「VK_LWIN + 扩展位」糊
    const QKeyEvent rWin(QEvent::KeyPress, Qt::Key_Meta, Qt::NoModifier, 0xE05C, 0x5B, 0);
    QCoreApplication::sendEvent(&renderer, const_cast<QKeyEvent *>(&rWin));
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0x5C);
    QCOMPARE(keys.at(0).at(2).toBool(), true);

    keys.clear();

    // 右 Shift 换码（VK_RSHIFT 0xA1），且不带扩展位
    const QKeyEvent rShift(QEvent::KeyPress, Qt::Key_Shift, Qt::NoModifier, 0x36, 0x10, 0);
    QCoreApplication::sendEvent(&renderer, const_cast<QKeyEvent *>(&rShift));
    QCOMPARE(keys.count(), 1);
    QCOMPARE(keys.at(0).at(0).toInt(), 0xA1);
    QCOMPARE(keys.at(0).at(2).toBool(), false);
}

void TestRenderer::buttonAndWheelCarryLastPosition()
{
    lanrdp::ScreenRenderer renderer;
    primeRenderer(renderer);

    // 先移到一个确定的位置：(480, 270) 在 960x540 控件里 = 归一化 (32768, 32768) 附近
    QSignalSpy moves(&renderer, &lanrdp::ScreenRenderer::mouseMoved);
    QMouseEvent moveEv(QEvent::MouseMove, QPointF(480, 270), QPointF(480, 270),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &moveEv);
    QCOMPARE(moves.count(), 1);
    const quint16 nx = moves.at(0).at(0).value<quint16>();
    const quint16 ny = moves.at(0).at(1).value<quint16>();

    // 按键/滚轮信号也必须带同一份坐标（新增的两个参数）
    QSignalSpy buttons(&renderer, &lanrdp::ScreenRenderer::mouseButtonChanged);
    QMouseEvent mPress(QEvent::MouseButtonPress, QPointF(480, 270), QPointF(480, 270),
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&renderer, &mPress);
    QCOMPARE(buttons.count(), 1);
    QCOMPARE(buttons.at(0).count(), 4);  // button + pressed + nx + ny
    QCOMPARE(buttons.at(0).at(2).value<quint16>(), nx);
    QCOMPARE(buttons.at(0).at(3).value<quint16>(), ny);

    QSignalSpy wheels(&renderer, &lanrdp::ScreenRenderer::mouseWheel);
    QWheelEvent wheelEv(QPointF(480, 270), QPointF(480, 270), QPoint(), QPoint(0, 120),
                        Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(&renderer, &wheelEv);
    QCOMPARE(wheels.count(), 1);
    QCOMPARE(wheels.at(0).count(), 3);  // delta + nx + ny
    QCOMPARE(wheels.at(0).at(1).value<quint16>(), nx);
    QCOMPARE(wheels.at(0).at(2).value<quint16>(), ny);

    // 从没移过鼠标、直接点一下：载荷里也必须带**这一下自己的位置**，
    // 而不是 (0,0)（那是左上角，会让第一次点击点错位置）。
    lanrdp::ScreenRenderer fresh;
    primeRenderer(fresh);
    QSignalSpy freshButtons(&fresh, &lanrdp::ScreenRenderer::mouseButtonChanged);
    QMouseEvent firstClick(QEvent::MouseButtonPress, QPointF(10, 10), QPointF(10, 10),
                           Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(&fresh, &firstClick);
    QCOMPARE(freshButtons.count(), 1);

    quint16 expectX = 0;
    quint16 expectY = 0;
    QVERIFY(lanrdp::ScreenRenderer::mapToNormalized(QPoint(10, 10), QSize(1920, 1080),
                                                    QSize(960, 540), &expectX, &expectY));
    QCOMPARE(freshButtons.at(0).at(2).value<quint16>(), expectX);
    QCOMPARE(freshButtons.at(0).at(3).value<quint16>(), expectY);
    QVERIFY2(!(expectX == 0 && expectY == 0), "首次点击不该退化成左上角 (0,0)");
}

// 提示层只属于「这一格有远端」的情况。本机预览格显示的是自己的桌面，
// 画「点击画面，即可操作对方电脑」是纯误导。
void TestRenderer::hintOnlyForCellsWithRemote()
{
    lanrdp::ScreenRenderer renderer;
    QVERIFY2(!renderer.inputHintVisible(), "没有画面时不该有提示");
    QVERIFY2(renderer.inputHintEnabled(), "默认应当认为本格可操作（控制格）");

    QImage image(64, 48, QImage::Format_ARGB32);
    image.fill(Qt::green);
    renderer.setFrame(image);
    QVERIFY2(renderer.inputHintVisible(), "有画面且键鼠未启用时应当提示");

    renderer.setInputHintEnabled(false);
    QVERIFY(!renderer.inputHintEnabled());
    QVERIFY2(!renderer.inputHintVisible(), "本格没有远端时不得提示");

    renderer.setInputHintEnabled(true);
    QVERIFY2(renderer.inputHintVisible(), "恢复后提示应当回来");

    renderer.setInputEnabled(true);
    QVERIFY2(!renderer.inputHintVisible(), "键鼠已接管时提示让位");
}

// 点提示 = 请求打开总开关。但「这一格没有远端」时不能发这个请求 ——
// 上层会据此打开**全窗口**的键鼠采集，交给一个没人接的渲染器，本机点击原地消失。
void TestRenderer::pressOnHintRequestsEnableOnlyWhenHintShown()
{
    lanrdp::ScreenRenderer renderer;
    QImage image(1920, 1080, QImage::Format_ARGB32);
    image.fill(Qt::darkGray);
    renderer.setFrame(image);
    renderer.resize(960, 540);

    QSignalSpy requests(&renderer, &lanrdp::ScreenRenderer::inputEnableRequested);

    QMouseEvent press(QEvent::MouseButtonPress, QPointF(10, 10), QPointF(10, 10),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);

    renderer.setInputHintEnabled(false);
    QCoreApplication::sendEvent(&renderer, &press);
    QCOMPARE(requests.count(), 0);

    renderer.setInputHintEnabled(true);
    QCoreApplication::sendEvent(&renderer, &press);
    QCOMPARE(requests.count(), 1);
}

namespace {

// 记录自己被按了几下：用来证明「焦点不在画面上时，Alt 没有被我们吞掉」
class RecordingLineEdit : public QLineEdit
{
public:
    int presses = 0;

protected:
    void keyPressEvent(QKeyEvent *event) override
    {
        ++presses;
        QLineEdit::keyPressEvent(event);
    }
};

// 造一个和真实主窗口同构的外壳：菜单栏 + 吃焦点的画面控件
lanrdp::ScreenRenderer *showWindowWithPicture(QMainWindow *win)
{
    win->menuBar()->addMenu(QStringLiteral("文件"))->addAction(QStringLiteral("退出"));
    auto *renderer = new lanrdp::ScreenRenderer;
    win->setCentralWidget(renderer);
    win->resize(640, 360);
    renderer->setInputEnabled(true);
    win->show();
    if (!QTest::qWaitForWindowExposed(win))
        return nullptr;
    win->activateWindow();
    renderer->setFocus(Qt::OtherFocusReason);
    return renderer;
}

} // namespace

// Alt 的抬起必须在**焦点已经被菜单栏抢走**之后仍然发到远端 —— 这正是原来丢键的时序：
// 按下时画面还有焦点，松开时焦点已经跑到菜单栏，那一下 KeyRelease 就再也到不了远端，
// 远端 Alt 永久停在按下态。
void TestRenderer::altIsRelayedToRemoteNotSwallowedLocally()
{
    QMainWindow win;
    lanrdp::ScreenRenderer *renderer = showWindowWithPicture(&win);
    QVERIFY(renderer);
    QTRY_COMPARE(QApplication::focusWidget(), static_cast<QWidget *>(renderer));

    auto *guard = new lanrdp::ModifierKeyGuard(&win);
    qApp->installEventFilter(guard);

    QSignalSpy keys(renderer, &lanrdp::ScreenRenderer::keyChanged);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_Alt, Qt::NoModifier, 0x38, 0x12, 0);
    QCoreApplication::sendEvent(renderer, &press);
    QCOMPARE(keys.count(), 1);   // 只来一次：转发的那份才是唯一送达的
    QCOMPARE(keys.at(0).at(0).toInt(), 0x12);
    QCOMPARE(keys.at(0).at(1).toBool(), true);

    // 复现「松开时焦点已在菜单栏」：抬起事件的目标不再是画面控件
    win.menuBar()->setFocus(Qt::MenuBarFocusReason);
    QKeyEvent release(QEvent::KeyRelease, Qt::Key_Alt, Qt::NoModifier, 0x38, 0x12, 0);
    QCoreApplication::sendEvent(win.menuBar(), &release);

    QCOMPARE(keys.count(), 2);
    QCOMPARE(keys.at(1).at(0).toInt(), 0x12);
    QCOMPARE(keys.at(1).at(1).toBool(), false);
}

// 焦点在对话框里时，Alt 仍归本机界面 —— 不能一概吞掉
void TestRenderer::altIsNotRelayedWhenFocusIsOutsideThePicture()
{
    QWidget win;
    auto *layout = new QVBoxLayout(&win);
    auto *edit   = new RecordingLineEdit;
    layout->addWidget(edit);
    win.show();
    QVERIFY(QTest::qWaitForWindowExposed(&win));
    win.activateWindow();
    edit->setFocus(Qt::OtherFocusReason);
    QTRY_COMPARE(QApplication::focusWidget(), static_cast<QWidget *>(edit));

    auto *guard = new lanrdp::ModifierKeyGuard(&win);
    qApp->installEventFilter(guard);

    QKeyEvent press(QEvent::KeyPress, Qt::Key_Alt, Qt::NoModifier, 0x38, 0x12, 0);
    QCoreApplication::sendEvent(edit, &press);
    QCOMPARE(edit->presses, 1);
}

// 菜单栏已经把焦点抢走时，必须立刻还给画面控件：
// 否则之后每一次按键都进菜单栏，远端一个键都收不到。
void TestRenderer::focusComesBackAfterMenuBarStealsIt()
{
    QMainWindow win;
    lanrdp::ScreenRenderer *renderer = showWindowWithPicture(&win);
    QVERIFY(renderer);
    QTRY_COMPARE(QApplication::focusWidget(), static_cast<QWidget *>(renderer));

    auto *guard = new lanrdp::ModifierKeyGuard(&win);
    qApp->installEventFilter(guard);

    win.menuBar()->setFocus(Qt::MenuBarFocusReason);
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget *>(win.menuBar()));
    QTRY_COMPARE(QApplication::focusWidget(), static_cast<QWidget *>(renderer));
}

QTEST_MAIN(TestRenderer)
#include "test_renderer.moc"
