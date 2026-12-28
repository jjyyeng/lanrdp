#include "viewer/KeyboardHook.h"

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace lanrdp {

namespace {

constexpr std::uint32_t kLlkhfExtended = 0x01u;   // LLKHF_EXTENDED
constexpr std::uint32_t kLlkhfInjected = 0x10u;   // LLKHF_INJECTED

#ifdef Q_OS_WIN
KeyboardHookPlatform::Callback g_hookCallback;
HHOOK                          g_hook = nullptr;

LRESULT CALLBACK lowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && g_hookCallback) {
        bool pressed = false;
        bool known = true;
        switch (wParam) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            pressed = true;
            break;
        case WM_KEYUP:
        case WM_SYSKEYUP:
            pressed = false;
            break;
        default:
            known = false;
            break;
        }
        if (known) {
            const auto *info = reinterpret_cast<const KBDLLHOOKSTRUCT *>(lParam);
            if (g_hookCallback(info->vkCode, info->scanCode, info->flags, pressed))
                return 1;   // 吞掉：不进系统 / 其他钩子
        }
    }
    return ::CallNextHookEx(nullptr, nCode, wParam, lParam);
}
#endif

} // namespace

bool decodeWinKey(const WinKeyEvent &event, std::uint16_t *vk, bool *extended)
{
    const std::uint32_t lowScan = event.scanCode & 0xFFu;
    const bool isWin = event.vk == 0x5Bu || event.vk == 0x5Cu
                       || lowScan == 0x5Bu || lowScan == 0x5Cu;
    if (!isWin)
        return false;

    // 0x5C 才是右 Win；扫描码没给（某些注入 / 测试）时退回 vkCode 判左右。
    const bool right = (lowScan == 0x5Cu)
                       || (lowScan != 0x5Bu && event.vk == 0x5Cu);
    if (vk)
        *vk = right ? 0x5Cu : 0x5Bu;
    if (extended)
        *extended = (event.flags & kLlkhfExtended) != 0;
    return true;
}

WinKeyAction decideWinKey(const WinKeyEvent &event, const WinKeyGate &gate)
{
    // 注入按键不碰：MouseWithoutBorders / AutoHotkey / 远程工具都可能 SendInput 注入。
    if ((event.flags & kLlkhfInjected) != 0)
        return WinKeyAction::PassThrough;
    if (!decodeWinKey(event, nullptr, nullptr))
        return WinKeyAction::PassThrough;

    if (event.pressed) {
        if (gate.alreadyCaptured)
            return WinKeyAction::Swallow;   // 重复按下 / 已吞过：继续吞，不再转发
        return gate.gateOpen ? WinKeyAction::SwallowAndForward : WinKeyAction::PassThrough;
    }

    // 抬起：只有「按下被我们吞过」才吞并配对转发；没吞过的按下系统自己见过，
    // 吞它的抬起会让本机 Win 永久按着。
    if (gate.alreadyCaptured)
        return WinKeyAction::SwallowAndForward;
    return WinKeyAction::PassThrough;
}

bool winKeyGateAllows(bool captureSetting,
                      bool windowActive,
                      bool rendererFocused,
                      bool rendererInputEnabled,
                      bool connectionReady)
{
    return captureSetting && windowActive && rendererFocused
           && rendererInputEnabled && connectionReady;
}

bool Win32KeyboardHookPlatform::install(const Callback &callback)
{
#ifdef Q_OS_WIN
    if (g_hook)
        return false;
    g_hookCallback = callback;
    g_hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, lowLevelKeyboardProc,
                                 ::GetModuleHandleW(nullptr), 0);
    if (!g_hook) {
        g_hookCallback = {};
        return false;
    }
    return true;
#else
    Q_UNUSED(callback);
    return false;
#endif
}

void Win32KeyboardHookPlatform::uninstall()
{
#ifdef Q_OS_WIN
    if (g_hook) {
        ::UnhookWindowsHookEx(g_hook);
        g_hook = nullptr;
    }
    g_hookCallback = {};
#endif
}

KeyboardHook::KeyboardHook(QObject *parent)
    : QObject(parent)
    , ownedPlatform_(std::make_unique<Win32KeyboardHookPlatform>())
{
}

KeyboardHook::~KeyboardHook()
{
    uninstall();
}

void KeyboardHook::setPlatform(KeyboardHookPlatform *platform)
{
    if (installed_)
        uninstall();
    platform_ = platform;
}

bool KeyboardHook::install()
{
    if (installed_)
        return true;

    KeyboardHookPlatform *platform = platform_ ? platform_ : ownedPlatform_.get();
    if (!platform)
        return false;

    const bool ok = platform->install(
        [this](std::uint32_t vk, std::uint32_t scanCode, std::uint32_t flags, bool pressed) {
            return handlePlatformKey(vk, scanCode, flags, pressed);
        });
    installed_ = ok;
    return ok;
}

void KeyboardHook::uninstall()
{
    KeyboardHookPlatform *platform = platform_ ? platform_ : ownedPlatform_.get();
    if (platform)
        platform->uninstall();
    installed_ = false;
    downLeft_.store(false, std::memory_order_relaxed);
    downRight_.store(false, std::memory_order_relaxed);
}

void KeyboardHook::setCaptureEnabled(bool on)
{
    captureEnabled_.store(on, std::memory_order_relaxed);
}

bool KeyboardHook::handlePlatformKey(std::uint32_t vk, std::uint32_t scanCode,
                                     std::uint32_t flags, bool pressed)
{
    WinKeyEvent event{vk, scanCode, flags, pressed};

    std::uint16_t outVk = 0;
    bool extended = false;
    const bool isWin = decodeWinKey(event, &outVk, &extended);
    const bool right = isWin && outVk == 0x5Cu;
    std::atomic<bool> &slot = right ? downRight_ : downLeft_;
    const bool already = isWin && slot.load(std::memory_order_relaxed);

    WinKeyGate gate;
    gate.gateOpen = captureEnabled_.load(std::memory_order_relaxed);
    gate.alreadyCaptured = already;

    const WinKeyAction action = decideWinKey(event, gate);
    if (action == WinKeyAction::PassThrough)
        return false;

    if (isWin) {
        if (event.pressed) {
            if (action == WinKeyAction::SwallowAndForward)
                slot.store(true, std::memory_order_relaxed);
        } else {
            slot.store(false, std::memory_order_relaxed);
        }
    }

    if (action == WinKeyAction::SwallowAndForward) {
        // 异步投递：回调里绝不直接 emit（槽里可能写日志 / 发帧，不能占钩子时间）。
        QMetaObject::invokeMethod(
            this, [this, outVk, extended, pressed]() {
                emit winKeyCaptured(outVk, extended, pressed);
            },
            Qt::QueuedConnection);
    }
    return true;
}

} // namespace lanrdp
