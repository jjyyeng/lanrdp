#include <QtTest/QtTest>

#include <QSignalSpy>

#include "viewer/KeyboardHook.h"

// K-1：捕获左右 Win 的低级键盘钩子（纯函数 + 假平台）。
//
// 这里不碰真的 SetWindowsHookEx：离线 / 无桌面会话里装钩子不可靠，而且真钩子
// 只能靠真机敲键盘验。钩子的行为契约（吞谁、放谁、注入过滤、左右 Win 解码、
// 抬起配对、门控真值表、异步转发、失败降级）全部在纯函数与假平台上钉住。

namespace {

constexpr std::uint32_t kExt      = 0x01u;   // LLKHF_EXTENDED
constexpr std::uint32_t kInjected = 0x10u;   // LLKHF_INJECTED

lanrdp::WinKeyEvent winEvent(std::uint32_t vk, std::uint32_t scan,
                             std::uint32_t flags, bool pressed)
{
    lanrdp::WinKeyEvent e;
    e.vk       = vk;
    e.scanCode = scan;
    e.flags    = flags;
    e.pressed  = pressed;
    return e;
}

class FakeKeyboardHookPlatform : public lanrdp::KeyboardHookPlatform
{
public:
    bool     failInstall    = false;
    int      installCount   = 0;
    int      uninstallCount = 0;
    Callback callback;

    bool install(const Callback &cb) override
    {
        ++installCount;
        if (failInstall)
            return false;
        callback = cb;
        return true;
    }

    void uninstall() override
    {
        ++uninstallCount;
        callback = {};
    }

    // 模拟系统递来一条键盘消息；返回值 = 钩子是否吞掉。
    bool fire(std::uint32_t vk, std::uint32_t scan, std::uint32_t flags, bool pressed)
    {
        return callback ? callback(vk, scan, flags, pressed) : false;
    }

    bool active() const { return static_cast<bool>(callback); }
};

} // namespace

class TestKeyboardHook : public QObject
{
    Q_OBJECT

private slots:
    void decodesLeftAndRightWinByScanCode();
    void passesThroughNonWinAndInjectedKeys();
    void decidesWinKeyByGateAndCaptureState();
    void gateRequiresAllFiveConditions();
    void hookSwallowsAndForwardsAsynchronously();
    void releaseStillSwallowedAfterGateCloses();
    void repeatPressWhileCapturedDoesNotForwardTwice();
    void failedInstallDegradesGracefully();
};

void TestKeyboardHook::decodesLeftAndRightWinByScanCode()
{
    std::uint16_t vk = 0;
    bool extended = false;

    // 左 Win：E0 5B，扩展位为 1
    auto left = winEvent(0x5B, 0x5B, kExt, true);
    QVERIFY(lanrdp::decodeWinKey(left, &vk, &extended));
    QCOMPARE(vk, quint16(0x5B));
    QVERIFY(extended);

    // 右 Win：扫描码低字节 0x5C —— 即使 vkCode 报成 0x5B 也按扫描码判右
    //（与 KeyMap 同一口径；左右 Win 都是扩展键，不能靠扩展位判左右）。
    auto rightByScan = winEvent(0x5B, 0x5C, kExt, true);
    QVERIFY(lanrdp::decodeWinKey(rightByScan, &vk, &extended));
    QCOMPARE(vk, quint16(0x5C));
    QVERIFY(extended);

    auto right = winEvent(0x5C, 0x5C, kExt, true);
    QVERIFY(lanrdp::decodeWinKey(right, &vk, &extended));
    QCOMPARE(vk, quint16(0x5C));

    auto notWin = winEvent(0x41, 0x1E, 0, true);
    QVERIFY(!lanrdp::decodeWinKey(notWin, &vk, &extended));
}

void TestKeyboardHook::passesThroughNonWinAndInjectedKeys()
{
    lanrdp::WinKeyGate open;
    open.gateOpen = true;

    // 普通键不归钩子管
    QCOMPARE(lanrdp::decideWinKey(winEvent(0x41, 0x1E, 0, true), open),
             lanrdp::WinKeyAction::PassThrough);

    // 注入的 Win 键一律放行（MouseWithoutBorders / AutoHotkey 等会 SendInput）
    QCOMPARE(lanrdp::decideWinKey(winEvent(0x5B, 0x5B, kExt | kInjected, true), open),
             lanrdp::WinKeyAction::PassThrough);
    QCOMPARE(lanrdp::decideWinKey(winEvent(0x5B, 0x5B, kExt | kInjected, false), open),
             lanrdp::WinKeyAction::PassThrough);

    // 即便已接管、门控关，注入键也不能再被吞
    lanrdp::WinKeyGate capturedClosed;
    capturedClosed.alreadyCaptured = true;
    QCOMPARE(lanrdp::decideWinKey(winEvent(0x5B, 0x5B, kExt | kInjected, false),
                                  capturedClosed),
             lanrdp::WinKeyAction::PassThrough);
}

void TestKeyboardHook::decidesWinKeyByGateAndCaptureState()
{
    const auto press   = winEvent(0x5B, 0x5B, kExt, true);
    const auto release = winEvent(0x5B, 0x5B, kExt, false);

    lanrdp::WinKeyGate closed;
    lanrdp::WinKeyGate open;
    open.gateOpen = true;

    // 门控关：放行（本机 Win 正常工作）
    QCOMPARE(lanrdp::decideWinKey(press, closed), lanrdp::WinKeyAction::PassThrough);
    // 门控开：吞并转发
    QCOMPARE(lanrdp::decideWinKey(press, open), lanrdp::WinKeyAction::SwallowAndForward);

    // 已吞过的重复按下：继续吞，但不再转发（避免远端重复 KeyDown）
    lanrdp::WinKeyGate repeatOpen;
    repeatOpen.gateOpen        = true;
    repeatOpen.alreadyCaptured = true;
    QCOMPARE(lanrdp::decideWinKey(press, repeatOpen), lanrdp::WinKeyAction::Swallow);
    lanrdp::WinKeyGate repeatClosed;
    repeatClosed.alreadyCaptured = true;
    QCOMPARE(lanrdp::decideWinKey(press, repeatClosed), lanrdp::WinKeyAction::Swallow);

    // 抬起配对：按下被吞过 → 吞并转发（即使门控已经关掉）
    QCOMPARE(lanrdp::decideWinKey(release, repeatClosed),
             lanrdp::WinKeyAction::SwallowAndForward);
    QCOMPARE(lanrdp::decideWinKey(release, repeatOpen),
             lanrdp::WinKeyAction::SwallowAndForward);

    // 没吞过的抬起必须放行 —— 否则系统自己见过的 Win 按下永远抬不起来
    QCOMPARE(lanrdp::decideWinKey(release, open), lanrdp::WinKeyAction::PassThrough);
    QCOMPARE(lanrdp::decideWinKey(release, closed), lanrdp::WinKeyAction::PassThrough);
}

void TestKeyboardHook::gateRequiresAllFiveConditions()
{
    QVERIFY(lanrdp::winKeyGateAllows(true, true, true, true, true));
    QVERIFY(!lanrdp::winKeyGateAllows(false, true, true, true, true));
    QVERIFY(!lanrdp::winKeyGateAllows(true, false, true, true, true));
    QVERIFY(!lanrdp::winKeyGateAllows(true, true, false, true, true));
    QVERIFY(!lanrdp::winKeyGateAllows(true, true, true, false, true));
    QVERIFY(!lanrdp::winKeyGateAllows(true, true, true, true, false));
}

void TestKeyboardHook::hookSwallowsAndForwardsAsynchronously()
{
    FakeKeyboardHookPlatform platform;
    lanrdp::KeyboardHook     hook;
    hook.setPlatform(&platform);

    QSignalSpy captured(&hook, &lanrdp::KeyboardHook::winKeyCaptured);

    QVERIFY(hook.install());
    QVERIFY(hook.isInstalled());
    QVERIFY(platform.active());
    hook.setCaptureEnabled(true);

    // 按下：同步返回「吞掉」，转发走 Queued（回调里不直接跑槽）
    QVERIFY(platform.fire(0x5B, 0x5B, kExt, true));
    QTRY_COMPARE(captured.count(), 1);
    QCOMPARE(captured.at(0).at(0).toUInt(), 0x5Bu);
    QCOMPARE(captured.at(0).at(1).toBool(), true);
    QCOMPARE(captured.at(0).at(2).toBool(), true);

    // 抬起：配对转发
    QVERIFY(platform.fire(0x5B, 0x5B, kExt, false));
    QTRY_COMPARE(captured.count(), 2);
    QCOMPARE(captured.at(1).at(0).toUInt(), 0x5Bu);
    QCOMPARE(captured.at(1).at(1).toBool(), true);
    QCOMPARE(captured.at(1).at(2).toBool(), false);

    // 右 Win 同样按 0x5C 转发
    QVERIFY(platform.fire(0x5B, 0x5C, kExt, true));
    QTRY_COMPARE(captured.count(), 3);
    QCOMPARE(captured.at(2).at(0).toUInt(), 0x5Cu);
    QVERIFY(platform.fire(0x5B, 0x5C, kExt, false));
    QTRY_COMPARE(captured.count(), 4);

    // 门控关闭：Win 放行，不吞不转
    hook.setCaptureEnabled(false);
    QVERIFY(!platform.fire(0x5B, 0x5B, kExt, true));
    QTest::qWait(20);
    QCOMPARE(captured.count(), 4);

    // 注入键放行
    hook.setCaptureEnabled(true);
    QVERIFY(!platform.fire(0x5B, 0x5B, kExt | kInjected, true));
    QTest::qWait(20);
    QCOMPARE(captured.count(), 4);

    // 非 Win 键放行
    QVERIFY(!platform.fire(0x41, 0x1E, 0, true));

    hook.uninstall();
    QVERIFY(!hook.isInstalled());
    QVERIFY(!platform.active());
}

void TestKeyboardHook::releaseStillSwallowedAfterGateCloses()
{
    FakeKeyboardHookPlatform platform;
    lanrdp::KeyboardHook     hook;
    hook.setPlatform(&platform);
    hook.setCaptureEnabled(true);
    QVERIFY(hook.install());

    QSignalSpy captured(&hook, &lanrdp::KeyboardHook::winKeyCaptured);

    QVERIFY(platform.fire(0x5B, 0x5B, kExt, true));
    QTRY_COMPARE(captured.count(), 1);

    // 按下被吞后门控关了（例如刚失焦 / 关掉键鼠）：松开时仍要吞 + 配对转发，
    // 否则远端 Win 永远按着，本机也会收到一个无配对的 Win 抬起。
    hook.setCaptureEnabled(false);
    QVERIFY(platform.fire(0x5B, 0x5B, kExt, false));
    QTRY_COMPARE(captured.count(), 2);
    QCOMPARE(captured.at(1).at(2).toBool(), false);
}

void TestKeyboardHook::repeatPressWhileCapturedDoesNotForwardTwice()
{
    FakeKeyboardHookPlatform platform;
    lanrdp::KeyboardHook     hook;
    hook.setPlatform(&platform);
    hook.setCaptureEnabled(true);
    QVERIFY(hook.install());

    QSignalSpy captured(&hook, &lanrdp::KeyboardHook::winKeyCaptured);

    QVERIFY(platform.fire(0x5B, 0x5B, kExt, true));
    QTRY_COMPARE(captured.count(), 1);

    // 同一颗 Win 的重复按下：吞掉但不转发第二遍
    QVERIFY(platform.fire(0x5B, 0x5B, kExt, true));
    QTest::qWait(20);
    QCOMPARE(captured.count(), 1);

    QVERIFY(platform.fire(0x5B, 0x5B, kExt, false));
    QTRY_COMPARE(captured.count(), 2);
}

void TestKeyboardHook::failedInstallDegradesGracefully()
{
    FakeKeyboardHookPlatform platform;
    platform.failInstall = true;
    lanrdp::KeyboardHook hook;
    hook.setPlatform(&platform);

    QVERIFY(!hook.install());
    QVERIFY(!hook.isInstalled());
    QVERIFY(!platform.active());

    // 没装上时门外调用 setCaptureEnabled 无副作用
    hook.setCaptureEnabled(true);
    QVERIFY(hook.captureEnabled());
    // 不转发任何东西
    QCOMPARE(platform.installCount, 1);

    // 析构时仍会走一次 uninstall（幂等，不崩）
    hook.setPlatform(nullptr);   // 换回自带平台前先显式卸载，验证不会重复崩
}

QTEST_MAIN(TestKeyboardHook)
#include "test_keyboardhook.moc"
