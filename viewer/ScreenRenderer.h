#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QPoint>
#include <QRect>
#include <QSet>
#include <QSize>
#include <QTimer>
#include <QWidget>

#include <functional>

class QDragEnterEvent;
class QDragLeaveEvent;
class QDropEvent;
class QFocusEvent;
class QKeyEvent;
class QMouseEvent;
class QMimeData;
class QWheelEvent;

namespace lanrdp {

// 远程画面显示控件：黑底、等比缩放、居中（letterbox）。
//
// 同时兼任控制端的输入采集面：开启 setInputEnabled 后把本控件上的
// 鼠标/键盘操作转换成平台无关的远程输入事件（发出信号，由上层封帧发送）。
class ScreenRenderer : public QWidget
{
    Q_OBJECT

public:
    explicit ScreenRenderer(QWidget *parent = nullptr);

    // 诊断日志出口（可空）。MainWindow 把它接到应用日志，真机排查长按连发时看。
    void setLogSink(std::function<void(const QString &)> sink);

    void  setFrame(const QImage &frame);
    void  clear();

    QImage frame() const { return frame_; }
    QSize  frameSize() const { return frame_.size(); }
    bool   hasFrame() const { return !frame_.isNull(); }

    // 是否开平滑缩放（双线性）。默认 true，只有排查问题时才关。
    // ⚠️ 关掉等于退回**最近邻** —— 文字会断成碎块。它不是性能开关，别长期关着。
    // 面积比 ≤ 1/4 时解码线程已经把画面 box 缩到格子尺寸，绘制期是 1:1 贴图，
    // 这个开关不起作用；其余缩小 / 放大都靠它。
    void setSmoothScaling(bool smooth);
    bool smoothScaling() const { return smooth_; }

    // 是否采集本控件的键鼠事件并转发为远程输入。
    // ⚠️ 关掉时会**自动补发全部抬起的键**（见 releaseAllPressed）—— 否则用户正按住的
    // Ctrl 会永久卡在远端。责任收在这里，谁关的开关都不必记得补。
    void setInputEnabled(bool enabled);
    bool inputEnabled() const { return inputEnabled_; }

    // 低级键盘钩子（K-1）转发的 raw-key 入口：绕过 QKeyEvent 的 Qt 键位映射，直接给
    // (vk, extended, pressed)。走与普通按键**同一套**记账 / 门控 / 连发规则：
    //   · 按下：受 inputEnabled_ 门控，记入 pressedKeys_ 并发 keyChanged；
    //   · 抬起：不受门控 —— 只要集合里有这笔就销账并补发，没记过则忽略（不凭空造事件）。
    // 返回 true 表示真的发出了一次键事件。目前只有左右 Win 经这里进来（钩子吞掉后
    // Qt 收不到该键的 QKeyEvent，若不共享 pressedKeys_，关开关 / 失焦时补发不出抬起）。
    bool handleRawKey(std::uint16_t vk, bool extended, bool pressed);

    // 未启用键鼠、且已有画面时，画面中央会画一层「键鼠控制未启用 · 点此开启」。
    // 本查询返回「此刻该提示是否在显示」（没有画面 / 已启用时恒为 false）。
    // 抽成函数是因为提示是画出来的（paintEvent），测试没法直接查一个 QPainter 结果。
    bool inputHintVisible() const { return inputHintEnabled_ && !inputEnabled_ && !frame_.isNull(); }

    // 这一格**有没有远端可操作**（默认 true）。本机预览格必须置 false：它显示的是
    // 自己的桌面，画「点此操作对方电脑」是误导，点下去还会把本机键鼠交给一个
    // 没有连接的渲染器（事件进去了、没人接）。
    // ⚠️ 不能拿 inputHintVisible() 兼任这个判据 —— 预览格**有画面**，
    // 那条式子对它恒为 true。
    void setInputHintEnabled(bool enabled);
    bool inputHintEnabled() const { return inputHintEnabled_; }

    // ---- 远端光标叠层（协议 v8）----
    // 被控端桌面抓屏位图不含鼠标指针，指针位置与形状由独立帧送来，这里叠在画面上。
    // 位置 = 光标**形状左上角**归一化到被抓显示器的比例坐标（0..65535，像素/尺寸）；
    // 形状像素为 ARGB32 预乘图，normW/normH 是同一口径下的显示尺寸（不随解码缩放变化）。
    void setRemoteCursorPos(bool visible, quint16 nx, quint16 ny);
    void setRemoteCursorShape(const QImage &shape, quint16 normW, quint16 normH);
    void resetRemoteCursor();
    bool remoteCursorVisible() const { return remoteCursorVisible_; }
    // 纯函数：把远端光标的归一化位置 / 尺寸还原成 target 内的像素矩形（左上角 = 位置）。
    static QRect remoteCursorRect(const QRect &target, quint16 nx, quint16 ny,
                                  quint16 normW, quint16 normH);

    // 把当前**所有**按下的键 / 鼠标键各补一次抬起，然后清空集合。
    // 幂等（集合为空时是 no-op）。调用时机：关开关 / 关格 / 令牌丢失 /
    // 本窗口失去激活（focusOutEvent 且 reason == ActiveWindowFocusReason）。
    // ⚠️ 窗口内失焦（点悬浮条 MouseFocusReason / 菜单栏 MenuBarFocusReason）**不**补发 ——
    // 那只是焦点在窗口内挪动，用户可能还按着键。
    void releaseAllPressed();

    // 无画面时的提示文字。
    // 控制端是「等待远程画面…」，被控端在预览关闭时是另一套文案 ——
    // 对被控端说「等待远程画面」语义不对，它自己就是画面源。
    void setIdleText(const QString &text);
    QString idleText() const { return idleText_; }

    // 这一格显示的是**最后一帧**（对端已断），不是活画面。
    // 画面**不清空**（用户还能看清远端断线前长什么样），改为压一层半透明暗色 +
    // 一句说明 —— 否则「停住的画面」看起来跟「卡住的活画面」一模一样。
    void setStale(bool on);
    bool isStale() const { return stale_; }
    void setStaleText(const QString &text);
    QString staleText() const { return staleText_; }

    // 被控端开启了隐私遮挡（协议 v11 `SCREEN_CURTAIN`）：整块画面盖黑 + 说明文案。
    // 被控端也会送一帧纯黑 IDR，这里再盖一层是双保险（旧帧 / 动画残留不会露出来），
    // 同时告诉用户「不是断线，是对方主动遮挡」。
    void setCurtained(bool on);
    bool isCurtained() const { return curtained_; }

    // 纯函数：把 frameSize 等比缩放进 widgetSize 后的目标矩形（居中）。
    static QRect scaledTargetRect(const QSize &frameSize, const QSize &widgetSize);

    // 当前画面等比缩放后落在控件内的矩形（letterbox 后的实际画面区）。
    // 无画面时返回空矩形 —— 调用方（悬浮条定位）据此退回「整格」布局。
    QRect pictureRect() const;

    // 纯函数：控件坐标 -> 画面内归一化坐标（0..65535）。
    // 落在 letterbox 留白区或控件外时钳到边界；画面/控件尺寸非法时返回 false。
    static bool mapToNormalized(const QPoint &widgetPos,
                                const QSize  &frameSize,
                                const QSize  &widgetSize,
                                quint16      *nx,
                                quint16      *ny);

    // 纯函数：从拖拽的 MIME 数据中挑出第一个本地文件路径。
    // 不是文件拖拽（纯文本 / 仅远程 URL / 空）时返回空串。不做存在性检查。
    static QString firstLocalFile(const QMimeData *mime);

signals:
    // 画面矩形变了（首帧、帧尺寸 / 宽高比变化、清屏）。控件自身 resize 不走它 ——
    // 那是子控件各自父 resize 事件的事。悬浮条靠它重新对齐到画面矩形。
    void pictureRectChanged();

    void mouseMoved(quint16 nx, quint16 ny);
    // 按键 / 滚轮都带**最后一次**归一化坐标：被控端的 SendInput 对按键 / 滚轮
    // 默认打在系统当前光标处，不带坐标就会落在远端的旧位置。
    void mouseButtonChanged(int button, bool pressed, quint16 nx, quint16 ny);
    void mouseWheel(int delta, quint16 nx, quint16 ny);
    void keyChanged(int virtualKey, bool pressed, bool extended);

    // 用户在「键鼠控制未启用」的提示上点了一下 —— 上层据此打开总开关
    //（等价于去【设置…】勾选「启用远程键鼠控制」）。
    void inputEnableRequested();

    // 用户把本地文件拖到画面区并放下。path 是本地文件系统路径。
    void fileDropped(const QString &path);

protected:
    void paintEvent(QPaintEvent *event) override;

    // 界面语言切换：两层提示（键鼠已接管 / 点击可操作）的文案是在 paintEvent
    // 里现取 tr() 的，所以重绘一次就是换语言。idleText_ 与 staleText_ 由上层
    // 重设（它们带状态，本类不自己编措辞）。
    void changeEvent(QEvent *event) override;

    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    // 本窗口失去激活（开始菜单 / 切到别的程序）：抬起会被系统送给新窗口，收不到就卡键。
    void focusOutEvent(QFocusEvent *event) override;

private:
    // 返回 true 表示已消费该事件（无论是否真的产生了远程事件）。
    bool handleKeyEvent(QKeyEvent *event, bool pressed);

    // 按下落地（Qt 路径与 raw-key 路径共用）：记账 → 发 keyChanged → 非修饰键起连发。
    void pressKey(std::uint16_t vk, bool extended);

    // Win 是否正被捕获按住（按下集合里有左 / 右 Win）—— Win+L 判据：本机锁屏
    // 由系统在更底层处理，拦不住；但 L 不能再转发给被控端，否则远端也一起锁。
    bool winKeyHeld() const;

    // 长按重复：记下当前要连发的复合键并启动起始延迟；stopKeyRepeat 清状态并停表。
    void beginKeyRepeat(std::uint32_t token, std::uint16_t vk, bool extended);
    void stopKeyRepeat();
    void writeLog(const QString &line);

    // 本控件坐标 -> 归一化坐标；拿不到（无画面 / 尺寸非法）时不做任何事。
    bool emitMove(const QPoint &widgetPos);

    // 远端光标此刻是否真的会画出来（可见 + 有合法形状 + 不是断线灰显）。
    bool remoteCursorDrawable() const;
    // 输入启用时本地指针：远端光标可画就藏掉本机箭头（避免双指针），否则显示普通箭头。
    void updateLocalCursorShape();

    QImage  frame_;
    bool    smooth_          = true;
    bool    inputEnabled_    = false;
    bool    inputHintEnabled_ = true;   // 本格有远端可操作（预览格置 false）
    bool    dropActive_   = false;  // 拖拽悬停中：画一圈高亮描边
    QString idleText_     = QStringLiteral("等待远程画面…");  // 可换的空态文案

    // 当前按下的键 / 鼠标键（记账在 press，销账在 release）。
    // 存在的唯一理由：**打断时要能补发抬起** —— 没有这份集合就补不出来，
    // 远端那个键会永久按下（按住 Ctrl 时远端整机不可用）。
    // ⚠️ 键盘存的是「复合键」（`pressedKeyToken(vk, extended)`），不是裸 vk：
    // 左右 Ctrl 共用同一个 VK，只按 vk 记会让两个键互相销账。
    QSet<std::uint32_t> pressedKeys_;
    QSet<int> pressedButtons_;  // Qt::MouseButton

    // 长按重复定时器：由控制端自己按固定节奏发重复 KeyDown，不依赖系统 autoRepeat
    // 事件（各端 / 远程会话 / 键盘设置下是否送、送多快都不一致）。
    QTimer              repeatTimer_;
    std::uint32_t       repeatToken_    = 0;      // 0 = 没有在连发
    std::uint16_t       repeatVk_       = 0;
    bool                repeatExtended_ = false;
    int                 repeatSent_     = 0;      // 本轮连发已发了几帧重复 KeyDown
    QElapsedTimer       repeatElapsed_;           // 本轮从首次按下起算
    std::function<void(const QString &)> logSink_;

    // 最后一次鼠标位置（归一化）。按键 / 滚轮载荷要带上它（注入端不认「当前光标」）。
    // 从没移过鼠标时为 (32768, 32768) = 正中，而不是 (0,0)（左上角）。
    quint16 lastNx_ = 32768;
    quint16 lastNy_ = 32768;

    // 远端光标状态（被控端推来的位置 + 形状）。
    bool    remoteCursorVisible_ = false;
    quint16 remoteCursorNx_      = 0;
    quint16 remoteCursorNy_      = 0;
    QImage  remoteCursorShape_;
    quint16 remoteCursorNormW_   = 0;
    quint16 remoteCursorNormH_   = 0;

    // 最后一帧的灰显
    bool    stale_        = false;

    // 被控端隐私遮挡中（整块画面盖黑）
    bool    curtained_    = false;
    QString staleText_    = QStringLiteral(
        "● 已断开：画面停在最后一帧\n（条上可【重连】或【关闭】这一格）");
};

} // namespace lanrdp
