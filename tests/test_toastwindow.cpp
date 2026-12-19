#include <QtTest/QtTest>

#include "app/ToastWindow.h"
#include "ui/Theme.h"

#include <QApplication>
#include <QGuiApplication>
#include <QImage>
#include <QScreen>
#include <QSignalSpy>

// 自绘提示窗的契约测试。
//
// 这条链要钉死的是「不依赖系统通知也能把提示送到人眼前」：
//   · 置顶、无边框、不抢输入焦点（被控端正在被操作时弹一下不能把焦点带走）；
//   · 落在主屏右下角、让开任务栏、不出屏；
//   · 到点自动消失、点一下立即收起（且不重复通知）；
//   · 连续两条时替换内容并重新计时，不叠窗；
//   · 颜色取当前主题，切换深浅后重画跟着变；圆角外要透出桌面。
//
// 真机上的「看得见」与「置顶盖住其他窗口」qoffscreen 测不到（它没有真实窗口栈），
// 这里能测的是窗口标志、属性、几何与真实像素。

class TestToastWindow : public QObject
{
    Q_OBJECT

private slots:
    void placesBottomRightAndNeverStealsFocus();
    void autoHideEmitsDismissedOnce();
    void clickDismissesImmediately();
    void repeatedShowReplacesContentAndRestartsCountdown();
    void paintsWithTheCurrentTheme();
    void longBodyStaysInsideTheDesktop();
};

void TestToastWindow::placesBottomRightAndNeverStealsFocus()
{
    lanrdp::ToastWindow toast;
    toast.setAutoHideMs(0);
    toast.showToast(QStringLiteral("收到文件"),
                    QStringLiteral("a.zip 已保存到 D:\\recv"));
    QCoreApplication::processEvents();

    QVERIFY(toast.isVisible());
    QCOMPARE(toast.title(), QStringLiteral("收到文件"));
    QCOMPARE(toast.body(), QStringLiteral("a.zip 已保存到 D:\\recv"));

    // 窗口本身：无边框、置顶、不进任务栏（Tool）、不接受焦点
    QVERIFY(toast.windowFlags().testFlag(Qt::FramelessWindowHint));
    QVERIFY(toast.windowFlags().testFlag(Qt::WindowStaysOnTopHint));
    QVERIFY(toast.windowFlags().testFlag(Qt::Tool));
    QVERIFY(toast.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
    QVERIFY(toast.testAttribute(Qt::WA_ShowWithoutActivating));
    QVERIFY(toast.testAttribute(Qt::WA_TranslucentBackground));
    QCOMPARE(toast.objectName(), QStringLiteral("lanrdpToast"));
    QVERIFY(QApplication::focusWidget() == nullptr);

    // 右下角、让开任务栏（availableGeometry 已扣掉任务栏）且不出屏
    QScreen *screen = QGuiApplication::primaryScreen();
    QVERIFY(screen);
    const QRect avail = screen->availableGeometry();
    const QRect geo = toast.geometry();
    QVERIFY2(avail.contains(geo), qPrintable(QStringLiteral("%1,%2 %3x%4")
                                                 .arg(geo.x()).arg(geo.y())
                                                 .arg(geo.width()).arg(geo.height())));
    QCOMPARE(geo.right(), avail.right() - 16);
    QCOMPARE(geo.bottom(), avail.bottom() - 16);
    QVERIFY(geo.width() <= 360);
    QVERIFY(geo.height() > 30);
}

void TestToastWindow::autoHideEmitsDismissedOnce()
{
    lanrdp::ToastWindow toast;
    toast.setAutoHideMs(80);
    QSignalSpy spy(&toast, &lanrdp::ToastWindow::dismissed);

    toast.showToast(QStringLiteral("收到文件"), QStringLiteral("说明"));
    QVERIFY(toast.isVisible());

    QTRY_VERIFY_WITH_TIMEOUT(!toast.isVisible(), 1000);
    QCOMPARE(spy.count(), 1);

    // 已经收起之后再收一次，不该再发一遍通知
    toast.dismiss();
    QCOMPARE(spy.count(), 1);
}

void TestToastWindow::clickDismissesImmediately()
{
    lanrdp::ToastWindow toast;
    toast.setAutoHideMs(60000);
    QSignalSpy spy(&toast, &lanrdp::ToastWindow::dismissed);

    toast.showToast(QStringLiteral("收到文件"), QStringLiteral("a.zip 已保存到 D:\\recv"));
    QVERIFY(toast.isVisible());

    QTest::mouseClick(&toast, Qt::LeftButton, Qt::NoModifier, QPoint(20, 20));

    QVERIFY(!toast.isVisible());
    QCOMPARE(spy.count(), 1);
}

void TestToastWindow::repeatedShowReplacesContentAndRestartsCountdown()
{
    lanrdp::ToastWindow toast;
    toast.setAutoHideMs(800);
    toast.showToast(QStringLiteral("收到文件"), QStringLiteral("a.zip 已保存到 D:\\recv"));

    QTest::qWait(500);
    QVERIFY(toast.isVisible());

    // 第二条覆盖第一条，并重新计时：再过 500 ms（距首次已 1000 ms）仍应还在
    toast.showToast(QStringLiteral("收到文件"), QStringLiteral("b.zip 已保存到 D:\\recv"));
    QCOMPARE(toast.body(), QStringLiteral("b.zip 已保存到 D:\\recv"));
    QTest::qWait(500);
    QVERIFY2(toast.isVisible(), "第二条提示应当重新计时，而不是沿用第一条的截止时间");

    QTRY_VERIFY_WITH_TIMEOUT(!toast.isVisible(), 1000);
}

void TestToastWindow::paintsWithTheCurrentTheme()
{
    const lanrdp::theme::Mode previous = lanrdp::theme::mode();

    lanrdp::ToastWindow toast;
    toast.setAutoHideMs(0);
    toast.showToast(QStringLiteral("收到文件"), QStringLiteral("a.zip 已保存到 D:\\recv"));
    QCoreApplication::processEvents();

    lanrdp::theme::setMode(lanrdp::theme::Mode::Dark);
    toast.applyTheme();
    const QImage dark = toast.grab().toImage();
    QVERIFY(!dark.isNull());

    // 圆角外必须透出桌面（透明），不是一块不透明的黑底
    QCOMPARE(dark.pixelColor(0, 0).alpha(), 0);

    // 窗框里面的底色取当前色板的 surface（取靠右的空白处，避开文字与描边）
    const int sampleX = toast.width() - 8;
    const int sampleY = toast.height() / 2;
    QCOMPARE(dark.pixelColor(sampleX, sampleY).rgb(),
             lanrdp::theme::colorsFor(lanrdp::theme::Mode::Dark).surface.rgb());

    // 左侧强调条取 accent
    QCOMPARE(dark.pixelColor(14, toast.height() / 2).rgb(),
             lanrdp::theme::colorsFor(lanrdp::theme::Mode::Dark).accent.rgb());

    // 切到浅色后重画：同一位置应当变成浅色主题的 surface
    lanrdp::theme::setMode(lanrdp::theme::Mode::Light);
    toast.applyTheme();
    const QImage light = toast.grab().toImage();
    QCOMPARE(light.pixelColor(sampleX, sampleY).rgb(),
             lanrdp::theme::colorsFor(lanrdp::theme::Mode::Light).surface.rgb());
    QVERIFY2(light.pixelColor(sampleX, sampleY).rgb()
                 != dark.pixelColor(sampleX, sampleY).rgb(),
             "切换主题后提示窗仍用旧配色");

    lanrdp::theme::setMode(previous);
}

void TestToastWindow::longBodyStaysInsideTheDesktop()
{
    lanrdp::ToastWindow toast;
    toast.setAutoHideMs(0);
    const QString longBody = QStringLiteral("D:\\")
                             + QString(600, QLatin1Char('x'));
    toast.showToast(QStringLiteral("收到文件"), longBody);
    QCoreApplication::processEvents();

    QScreen *screen = QGuiApplication::primaryScreen();
    QVERIFY(screen);
    const QRect avail = screen->availableGeometry();
    const QRect geo = toast.geometry();
    QVERIFY2(avail.contains(geo), "超长正文把提示窗顶出了桌面");
    // 正文至多 4 行：高度不能随内容无限长
    QVERIFY2(geo.height() < 320,
             qPrintable(QStringLiteral("正文没有限行，高度 %1").arg(geo.height())));
}

QTEST_MAIN(TestToastWindow)
#include "test_toastwindow.moc"
