#pragma once

#include <QObject>
#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace lanrdp {

// 低级键盘钩子（K-1）：只处理左右 Win。
//
// 为什么必须走 WH_KEYBOARD_LL：本机开始菜单由 Windows shell 直接应答 Win 键，
// Qt keyPressEvent 里 accept() 拦不住，RegisterHotKey 也注册不了 Win（系统保留
// 修饰键）。只有低级键盘钩子能在按键到达 shell 之前把消息吞掉。
//
// 本文件把「这笔消息该不该吞」拆成纯函数（decideWinKey / decodeWinKey /
// winKeyGateAllows），Win32 安装与回调放在平台层（可注入假实现供单测）——
// 没有桌面会话的环境里 SetWindowsHookEx 未必成功，门控真值表与配对规则不能
// 只靠真机碰运气。

// 一条原始按键消息（字段口径 = KBDLLHOOKSTRUCT）。
struct WinKeyEvent
{
    std::uint32_t vk       = 0;      // vkCode
    std::uint32_t scanCode = 0;      // scanCode
    std::uint32_t flags    = 0;      // flags（LLKHF_EXTENDED / LLKHF_INJECTED / LLKHF_UP …）
    bool          pressed  = false;  // true = 按下（WM_KEYDOWN / WM_SYSKEYDOWN）
};

// 门控输入。alreadyCaptured = 这笔键此前按下时已被我们吞过（抬起必须配对）。
struct WinKeyGate
{
    bool gateOpen        = false;
    bool alreadyCaptured = false;
};

enum class WinKeyAction
{
    PassThrough,        // 交给系统：不吞
    Swallow,            // 吞掉，不转发
    SwallowAndForward,  // 吞掉并转给远端
};

// 纯函数：判定一条按键消息的命运。
// · 只认左右 Win（decodeWinKey 为真）；其他键一律放行；
// · 注入的按键（LLKHF_INJECTED）一律放行 —— 本机可能有 MouseWithoutBorders /
//   AutoHotkey 之类的 SendInput 注入，不滤会误抓甚至递归；
// · 按下：门控开才吞并转发；已吞过（系统重复按下）只吞不重复转发；门控关放行；
// · 抬起：只有「按下被我们吞过」才吞并转发（否则系统自己见过那次按下，
//   吞掉抬起会让本机 Win 卡在按下态）；没吞过的抬起永远放行。
WinKeyAction decideWinKey(const WinKeyEvent &event, const WinKeyGate &gate);

// 纯函数：把 Win 键消息解成远端口径的 (vk, extended)。
// 左右按扫描码低字节分（0x5C 才是右 Win，与 viewer/KeyMap 同一口径）——
// 左右 Win 都是扩展键（E0 5B / E0 5C），不能靠扩展位判左右。
// 不是左右 Win 时返回 false。
bool decodeWinKey(const WinKeyEvent &event, std::uint16_t *vk, bool *extended);

// 纯函数：门控真值表。五项全真才允许吞 Win：
// 设置开了 + 本窗口激活 + 画面控件有焦点 + 该控件开着键鼠控制 + 该格连接已握手。
bool winKeyGateAllows(bool captureSetting,
                      bool windowActive,
                      bool rendererFocused,
                      bool rendererInputEnabled,
                      bool connectionReady);

// 平台层：真正的实现调 SetWindowsHookEx；测试注入假实现（仿 HotkeyPlatform）。
// 回调返回 true = 吞掉（平台层不调 CallNextHookEx），false = 放行。
class KeyboardHookPlatform
{
public:
    using Callback = std::function<bool(std::uint32_t vk, std::uint32_t scanCode,
                                        std::uint32_t flags, bool pressed)>;

    virtual ~KeyboardHookPlatform() = default;

    virtual bool install(const Callback &callback) = 0;
    virtual void uninstall() = 0;
};

// 真正的 Windows 实现：WH_KEYBOARD_LL 挂在安装它的线程（GUI 线程，Qt 消息循环
// 负责泵消息），不需要 DLL，hMod = GetModuleHandleW(nullptr)。
// 同一进程只支持一个活动钩子（落在一个静态槽里）；安装失败返回 false。
class Win32KeyboardHookPlatform : public KeyboardHookPlatform
{
public:
    bool install(const Callback &callback) override;
    void uninstall() override;
};

// 钩子的拥有者：装卸、门控开关、吞掉后的异步转发。
//
// ⚠️ 回调纪律：平台回调里只做判定 + 入队（QMetaObject::invokeMethod，Queued），
// 不写日志、不直接 emit 给重槽 —— 回调超过 LowLevelHooksTimeout（约 300 ms）
// 会被系统静默摘钩，全系统 Win 键就再也不受控。
class KeyboardHook : public QObject
{
    Q_OBJECT

public:
    explicit KeyboardHook(QObject *parent = nullptr);
    ~KeyboardHook() override;

    // 注入平台实现（测试用）。**不接管所有权**，且必须比本对象活得久；
    // 析构时本类会回头调它的 uninstall()。
    void setPlatform(KeyboardHookPlatform *platform);

    // 幂等。返回 false = 平台安装失败（调用方负责降级与提示）。
    bool install();
    void uninstall();
    bool isInstalled() const { return installed_; }

    // 门控快照（原子写，回调线程只读它，绝不跨线程碰 Qt 对象）。
    void setCaptureEnabled(bool on);
    bool captureEnabled() const { return captureEnabled_.load(std::memory_order_relaxed); }

    // 平台回调落到这里（也公开给测试直接喂消息）。返回 true = 吞掉。
    bool handlePlatformKey(std::uint32_t vk, std::uint32_t scanCode,
                           std::uint32_t flags, bool pressed);

signals:
    // 被吞掉且需要转发的 Win 按下 / 抬起（Queued 投递，不在钩子回调内直接跑槽）。
    void winKeyCaptured(std::uint16_t vk, bool extended, bool pressed);

private:
    std::unique_ptr<KeyboardHookPlatform> ownedPlatform_;
    KeyboardHookPlatform                  *platform_ = nullptr;
    bool                                   installed_ = false;
    std::atomic<bool>                      captureEnabled_{false};
    // 左右 Win 各记一份「按下已被我们吞过」，抬起时用来配对。
    std::atomic<bool>                      downLeft_{false};
    std::atomic<bool>                      downRight_{false};
};

} // namespace lanrdp
