#pragma once

#include <QRect>
#include <QSize>
#include <QString>
#include <QWidget>

class QContextMenuEvent;
class QEnterEvent;
class QHBoxLayout;
class QKeyEvent;
class QLabel;
class QMouseEvent;
class QPaintEvent;
class QTimer;
class QToolButton;
class QWheelEvent;

namespace lanrdp {

// 视窗顶部悬浮操作条。
//
// 它是**独立子控件**（挂在画面控件之下、覆盖其顶部）而不是画面控件里的一段事件
// 处理 —— 这不是随手选的实现，而是被三条实测约束逼出来的：
// · 画面区的右键**已经属于远端**（远端右键菜单是最高频动作之一），本地不能抢；
// · `QWidget::mouseDoubleClickEvent()` 的默认实现**会转手再调一次**
// `mousePressEvent()` ⇒ 拿双击做本地动作时，第二下照样被转发给远端；
// · `Escape` 在 `viewer/KeyMap.cpp` 里被映射成 0x1B 且 `keyChanged` 无条件转发，
// 连"未持令牌"这条路径都会顺手发一帧令牌申请。
// ⇒ 唯一的干净办法：让本地手势落在**事件根本到不了画面控件**的地方。
//
// 本类刻意很薄：条高固定、纵向贴顶、横向跟随画面矩形（letterbox 黑边里对齐画面，
// 不是整格满宽）；内容（标题 / 按钮 / 菜单）全部由调用方通过 title() /
// actionLayout() / setMenu() 填入 —— 因为「被控端」与「控制端」的条内容不同，
// 还会**每条连接一份**。
class ScreenOverlayBar : public QWidget
{
    Q_OBJECT

public:
    explicit ScreenOverlayBar(QWidget *parent = nullptr);

    // 条高（**逻辑**像素）。物理像素由 Qt 按 devicePixelRatio 放大 ——
    // 本机 4K@150% 实测：物理 = 逻辑 × 1.5 + 17（dock 边框），条同理。
    static int barHeight();

    // 自动隐藏热区高（逻辑像素）：条隐藏时，鼠标**无按键**进入画面顶部这一带
    // （横向与条的目标矩形对齐）悬停约 250 ms 才唤出条；离开约 1 s 后收起。
    static int hotZoneHeight();

    // 显示策略，由 MainWindow 统一按全局开关 / 连接状态 / 格数下发（三者一起设，
    // 避免分开设置出现「先显后隐」的闪烁）：
    // · hiddenBySettings = 【设置… → 隐藏悬浮操作条】（彻底隐藏，热区也不唤出）
    // · alwaysVisible    = 【视图 → 悬浮操作条常显】勾选
    // · autoHideAllowed  = 单格且连接活着（多格 / 空态 / 断线一律常显）
    // 自动隐藏生效还需父控件已有画面；生效后实际显隐由本类按鼠标位置 / 菜单 / 延时决定。
    void setDisplayPolicy(bool hiddenBySettings, bool alwaysVisible, bool autoHideAllowed);

    // 纯函数：给定父控件尺寸、画面矩形与条内容最小宽，算出本条应当占据的矩形。
    // · 横向跟随画面矩形：x = 画面.left、宽 = 画面宽；画面比内容还窄时按
    //   minContentWidth 外扩并居中于画面（不超出父控件）。
    // · 纵向贴顶：上黑边 ≥ 条高 ⇒ y=0（整个落在黑边里，不压画面）；否则
    //   y=画面.top（仍会压住画面顶部，与旧行为一致）。
    // · 无画面（pictureRect 为空）退回贴顶满宽 —— 空格 / 未连接时条仍是这一格
    //   唯一操作面，不能因为还没画面就缩成一条线。
    // 抽成静态纯函数是为了把定位规则钉在单测里，不必起真窗口。
    static QRect geometryFor(const QSize &parentSize,
                             const QRect &pictureRect = QRect(),
                             int minimumWidth = 0);

    void    setTitle(const QString &text);
    QString title() const;

    // 这一格连接的状态，只画一个 7px 圆点。
    //
    // 一控多时几格标题并排，扫颜色比逐条读「（已断开）」快。
    // ⚠️ 颜色只是**辅助**：标题文字里的状态说明仍然保留 —— 只靠颜色区分状态，
    // 对色弱用户等于没有信息。
    enum class Status {
        Idle,           // 未连接 / 不适用（未选模式、被控端本机）
        Connected,      // 已连上
        Reconnecting,   // 断线后正在自动重连
        Disconnected,   // 已断开
    };
    void   setStatus(Status status);
    Status status() const { return status_; }

    // 这一格是否「被选中」（一控多的焦点指示）。
    // 选中只画**左侧一小段**强调色竖条 —— **不改尺寸**：加边框会挤占画面高度，
    // 让显示预算跟着抖（解码器可能因此重建）。
    // 不用「整条底边横线」：条宽能到 1600+ 像素，一条贯穿全宽的饱和色在深色
    // 画面上比画面本身还抢眼，看起来像装饰条而不是选中标记。
    void setSelected(bool on);
    bool isSelected() const { return selected_; }

    // 右侧动作区。调用方自行 addWidget —— 条不预设任何按钮。
    QHBoxLayout *actionLayout() const { return actions_; }

    // 换了主题：重装条内样式并重绘。
    //
    // 条自己带一份 QSS（条高 30，用不了全局那套 padding），换主题时它不会
    // 自动跟着变 —— 不重装的话，浅色主题下端上来一条深色条。
    void applyTheme();

signals:
    // 双击条（标题区）= 占满 / 还原这一格。
    // 只发信号、不认识「占满」这件事 —— 布局归 ViewGrid / 窗口，条不该知道它。
    // 画面上的双击**收不到这里**：条的按钮是子控件，事件先给它们；而画面的双击属于远端。
    void doubleClicked();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;  // 跟随父控件尺寸 / 最小宽变化 / 热区鼠标
    // 只为把右键盘事件吃掉（否则会冒泡给画面控件 = 在远端弹菜单），不弹任何菜单。
    void contextMenuEvent(QContextMenuEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void enterEvent(QEnterEvent *event) override;
    void leaveEvent(QEvent *event) override;

    // ⚠️ 下面这一组**必须显式吞掉**（`event->accept()`），不是可有可无的样板：
    // Qt 里**未处理（ignore）的鼠标事件会向上冒泡给父控件**，而条的父控件正是
    // 画面控件 —— 不吞的话「点一下条」等于「点一下远端」，远端会莫名其妙地
    // 被执行操作。这条由 tests/test_mainwindow_ui.cpp 的
    // `overlayBarDoesNotForwardInputToRemote` 钉住（第一版就是漏了它，
    // 实测 5 次点击全部冒泡到了画面控件）。
    // 键盘同理（未处理的 keyPress 也会冒泡，而 Esc 会被无条件转发给远端）。
    // 另加一条 `Qt::WA_NoMousePropagation` 属性做双保险。
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;

private:
    void relayout();
    // 按当前策略 / 画面 / 鼠标格态算出是否该显示；唯一改本类显隐的地方。
    void syncVisibility();
    // 自动隐藏此刻是否生效（策略允许 + 父控件已有画面；断线保留的最后一帧由
    // MainWindow 通过 autoHideAllowed=false 排除 —— 本类看不到连接状态）。
    bool autoHideActive() const;
    bool popupOrModalActive() const;
    bool cursorOnBar() const;
    QRect hotZoneRect() const;

    QLabel      *title_      = nullptr;
    QHBoxLayout *actions_    = nullptr;
    bool         selected_   = false;
    Status       status_     = Status::Idle;

    bool hiddenBySettings_ = false;
    bool alwaysVisible_    = false;
    bool autoHideAllowed_  = false;
    bool autoHideWasActive_ = false;
    bool revealed_          = false;  // 热区悬停已唤出（收起定时器到点才清）
    bool hotZoneHovered_    = false;  // 最近一次父控件鼠标事件：在热区且无按键
    bool popupForceShown_   = false;  // 上一次巡检时菜单 / 模态对话框是否开着

    QTimer *revealTimer_ = nullptr;   // 热区悬停延时
    QTimer *hideTimer_   = nullptr;   // 离开后收起延时
    QTimer *guardTimer_  = nullptr;   // 菜单 / 对话框开关巡检
};

} // namespace lanrdp
