#include "viewer/ScreenOverlayBar.h"

#include "ui/Theme.h"
#include "viewer/ScreenRenderer.h"

#include <QApplication>
#include <QContextMenuEvent>
#include <QCursor>
#include <QEnterEvent>
#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QTimer>
#include <QToolButton>
#include <QWheelEvent>

namespace lanrdp {

namespace {

// 条高（逻辑像素）。取 30 是被两头夹出来的：
// · 再矮：条内按钮会被裁（Qt 默认控件的 sizeHint 就接近这个数）；
// · 再高：明显吃掉远端窗口的标题栏 —— 远端窗口的「最大化 / 关闭」按钮会点不到。
constexpr int kBarHeight = 30;

// 自动隐藏（方案 C）的时序：热区 40 逻辑 px、悬停 250 ms 才唤出、离开 1 s 收起、
// 菜单 / 弹窗 / 按键按住时每 300 ms 复检一次；菜单开关每 250 ms 巡检一次。
constexpr int kHotZoneHeight   = 40;
constexpr int kRevealDelayMs   = 250;
constexpr int kHideDelayMs     = 1000;
constexpr int kRecheckDelayMs  = 300;
constexpr int kGuardIntervalMs = 250;

} // namespace

int ScreenOverlayBar::barHeight()
{
    return kBarHeight;
}

int ScreenOverlayBar::hotZoneHeight()
{
    return kHotZoneHeight;
}

QRect ScreenOverlayBar::geometryFor(const QSize &parentSize,
                                    const QRect &pictureRect,
                                    int minimumWidth)
{
    const int parentW = qMax(0, parentSize.width());
    if (parentW <= 0)
        return QRect(0, 0, 0, kBarHeight);

    // 无画面：退回贴顶满宽（空格 / 未连接 / 断线清图时，条仍是这一格唯一的操作面）。
    if (pictureRect.isEmpty() || pictureRect.width() <= 0)
        return QRect(0, 0, parentW, kBarHeight);

    // 横向：跟随画面矩形；画面比条内容还窄时按最小内容宽外扩（居中于画面），
    // 但不超过父控件宽。
    const int width = qMin(parentW, qMax(pictureRect.width(), qMax(0, minimumWidth)));

    // 纵向：上黑边够高（≥ 条高）就贴控件顶 —— 整个落在黑边里，不压画面；
    // 否则贴画面顶（仍会压住画面顶部 30 逻辑 px，与旧行为一致）。
    const int y = pictureRect.top() >= kBarHeight ? 0 : pictureRect.top();

    // 宽度等于画面宽时 x 严格等于画面左边界；外扩时才相对画面中心居中。
    int x = pictureRect.left() - (width - pictureRect.width()) / 2;
    x = qBound(0, x, parentW - width);
    return QRect(x, y, width, kBarHeight);
}

ScreenOverlayBar::ScreenOverlayBar(QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("overlayBar"));
    setFixedHeight(kBarHeight);
    setAutoFillBackground(false);   // 自己画（半透明），不走 palette

    // 条必须自带可见光标。控制对方时画面控件会把光标设成 BlankCursor（远端光标
    // 画在画面里，系统箭头要藏掉），而条是画面控件的子控件 —— 不显式设就**继承**
    // BlankCursor ⇒ 鼠标移到条上光标消失，按钮像盲点（没连被控端时画面控件是普通
    // 箭头，所以只在连接状态下出现）。条上全是本地按钮，始终用普通箭头。
    setCursor(Qt::ArrowCursor);

    // 「点条 = 点远端」的第二道保险（第一道是下面那组事件覆写里显式 accept）。
    // 单靠这个属性也能拦住鼠标冒泡，但键盘事件不受它管，所以两者都写。
    setAttribute(Qt::WA_NoMousePropagation, true);

    // 紧凑化：主窗口那份 QSS 给按钮定了 min-height 26px，条里放不下。
    // 条内统一用 QToolButton 并单独收紧（工具按钮本来就该扁平紧凑）。
    // 注意：QToolButton 没设 icon 时会自动按「只显示文字」算尺寸，所以 setText 可见。
    //
    // 配色不写在这里 —— 条内的样式与全局主题共用同一份色板，见 ui/Theme.cpp。
    // 条压在画面上，无论下面是白色网页还是深色壁纸都得站得住，所以它的底与字
    // 必须成对取自同一套色板（深色主题深底浅字，浅色主题浅底深字）。
    applyTheme();

    auto *root = new QHBoxLayout(this);
    // 左边留 16：多出来的 8px 是给状态点的（画在 x≈9，不与标题重叠）。
    root->setContentsMargins(16, 0, 8, 0);
    root->setSpacing(6);

    title_ = new QLabel(this);
    title_->setObjectName(QStringLiteral("overlayTitle"));
    root->addWidget(title_);

    actions_ = new QHBoxLayout();
    actions_->setContentsMargins(0, 0, 0, 0);
    actions_->setSpacing(6);
    root->addLayout(actions_);

    root->addStretch(1);

    // ---- 自动隐藏定时器 ----
    revealTimer_ = new QTimer(this);
    revealTimer_->setSingleShot(true);
    connect(revealTimer_, &QTimer::timeout, this, [this] {
        if (!autoHideActive() || !hotZoneHovered_)
            return;
        if (popupOrModalActive())
            return;
        revealed_ = true;
        syncVisibility();
    });

    hideTimer_ = new QTimer(this);
    hideTimer_->setSingleShot(true);
    connect(hideTimer_, &QTimer::timeout, this, [this] {
        if (!autoHideActive()) {
            syncVisibility();
            return;
        }
        if (popupOrModalActive()) {
            hideTimer_->start(kRecheckDelayMs);
            return;
        }
        if (hotZoneHovered_)
            return;   // 仍在热区：不收起（离开时父控件的鼠标事件会重新计时）
        if (cursorOnBar()) {
            hideTimer_->start(kRecheckDelayMs);
            return;
        }
        revealed_ = false;
        syncVisibility();
    });

    guardTimer_ = new QTimer(this);
    guardTimer_->setInterval(kGuardIntervalMs);
    connect(guardTimer_, &QTimer::timeout, this, [this] {
        if (!autoHideActive()) {
            guardTimer_->stop();
            return;
        }
        const bool popup = popupOrModalActive();
        if (popup == popupForceShown_)
            return;
        popupForceShown_ = popup;
        if (popup) {
            // 菜单 / 对话框开着的期间鼠标在菜单里，不算停在热区；条由弹窗强制显示。
            revealed_ = false;
            hotZoneHovered_ = false;
            revealTimer_->stop();
        }
        syncVisibility();
        if (!popup && autoHideActive() && !isHidden() && !hideTimer_->isActive())
            hideTimer_->start(kHideDelayMs);
    });

    // 跟随**父控件**尺寸变化。做成 eventFilter 而不是让父控件回调本类，
    // 是为了「谁拥有画面谁不管条」—— 每个视窗一份，父控件不必知道有它。
    if (parent) {
        parent->installEventFilter(this);
        // 画面矩形变了（首帧 / 帧尺寸变化 / 清屏）也要重新对齐并重算显隐 —— 只靠父
        // resize 收不到「同一尺寸里画面从 16:9 换成 4:3」这种变化，也收不到首帧。
        if (auto *renderer = qobject_cast<ScreenRenderer *>(parent)) {
            connect(renderer, &ScreenRenderer::pictureRectChanged,
                    this, &ScreenOverlayBar::relayout);
            connect(renderer, &ScreenRenderer::pictureRectChanged,
                    this, &ScreenOverlayBar::syncVisibility);
        }
    }

    // 条内按钮显隐 / 标题文字变化会改最小内容宽（LayoutRequest）；窄画面下外扩
    // 宽度依赖它，所以也听自己的布局请求。
    installEventFilter(this);

    relayout();
}

void ScreenOverlayBar::setTitle(const QString &text)
{
    if (title_)
        title_->setText(text);
}

QString ScreenOverlayBar::title() const
{
    return title_ ? title_->text() : QString();
}

void ScreenOverlayBar::applyTheme()
{
    setStyleSheet(lanrdp::theme::overlayBarStyleSheet());
    update();   // 底色与状态点是自绘的，样式换了得重画
}

void ScreenOverlayBar::setSelected(bool on)
{
    if (selected_ == on)
        return;
    selected_ = on;
    update();   // 只重画，不动几何 —— 见头文件的说明
}

void ScreenOverlayBar::setStatus(Status status)
{
    if (status_ == status)
        return;
    status_ = status;
    update();
}

void ScreenOverlayBar::relayout()
{
    QWidget *parent = parentWidget();
    if (!parent)
        return;

    // 父控件是画面控件时取当前画面矩形；不是（或还没画面）按无画面处理 = 满宽。
    QRect picture;
    if (auto *renderer = qobject_cast<ScreenRenderer *>(parent))
        picture = renderer->pictureRect();

    const QRect target = geometryFor(parent->size(), picture, minimumSizeHint().width());
    if (geometry() != target)
        setGeometry(target);
    raise();   // 必须压在画面之上（resize 后重保一次，别被后来者盖住）
}

void ScreenOverlayBar::setDisplayPolicy(bool hiddenBySettings, bool alwaysVisible,
                                       bool autoHideAllowed)
{
    if (hiddenBySettings_ == hiddenBySettings
        && alwaysVisible_ == alwaysVisible
        && autoHideAllowed_ == autoHideAllowed) {
        return;
    }
    hiddenBySettings_ = hiddenBySettings;
    alwaysVisible_    = alwaysVisible;
    autoHideAllowed_  = autoHideAllowed;
    syncVisibility();
}

bool ScreenOverlayBar::autoHideActive() const
{
    if (hiddenBySettings_ || alwaysVisible_ || !autoHideAllowed_)
        return false;
    const auto *renderer = qobject_cast<ScreenRenderer *>(parentWidget());
    return renderer && renderer->hasFrame();
}

bool ScreenOverlayBar::popupOrModalActive() const
{
    return QApplication::activePopupWidget() != nullptr
           || QApplication::activeModalWidget() != nullptr;
}

bool ScreenOverlayBar::cursorOnBar() const
{
    if (isHidden())
        return false;
    const QWidget *w = QApplication::widgetAt(QCursor::pos());
    return w && (w == this || isAncestorOf(w));
}

QRect ScreenOverlayBar::hotZoneRect() const
{
    const QWidget *parent = parentWidget();
    if (!parent)
        return QRect();
    QRect picture;
    if (const auto *renderer = qobject_cast<const ScreenRenderer *>(parent))
        picture = renderer->pictureRect();
    const QRect target = geometryFor(parent->size(), picture, minimumSizeHint().width());
    if (target.width() <= 0)
        return QRect();
    return QRect(target.left(), 0, target.width(), kHotZoneHeight);
}

void ScreenOverlayBar::syncVisibility()
{
    const bool active = autoHideActive();
    if (!active) {
        revealed_ = false;
        hotZoneHovered_ = false;
        popupForceShown_ = false;
        revealTimer_->stop();
        hideTimer_->stop();
        guardTimer_->stop();
    } else {
        if (!autoHideWasActive_) {
            revealed_ = false;
            hotZoneHovered_ = false;
        }
        if (!guardTimer_->isActive())
            guardTimer_->start();
    }
    autoHideWasActive_ = active;

    const bool want = !hiddenBySettings_
                      && (!active || revealed_ || popupOrModalActive() || cursorOnBar());
    if (!want) {
        if (!isHidden())
            hide();
        return;
    }
    relayout();
    if (isHidden())
        show();
    raise();
}

bool ScreenOverlayBar::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == parentWidget()) {
        if (event->type() == QEvent::Resize) {
            relayout();
        } else if (event->type() == QEvent::MouseMove && autoHideActive()) {
            auto *me = static_cast<QMouseEvent *>(event);
            // 按住鼠标时不算「停在热区」：否则用户拖拽 / 准备点远端顶部时条会弹出来
            // 盖住目标，同一次点击就落在本地按钮上了。
            const bool inside = me->buttons() == Qt::NoButton
                                && hotZoneRect().contains(me->position().toPoint());
            hotZoneHovered_ = inside;
            if (inside) {
                hideTimer_->stop();
                if (isHidden() && !revealTimer_->isActive())
                    revealTimer_->start(kRevealDelayMs);
            } else {
                revealTimer_->stop();
                if (!isHidden() && !hideTimer_->isActive())
                    hideTimer_->start(kHideDelayMs);
            }
        } else if (event->type() == QEvent::MouseButtonPress && autoHideActive()) {
            // 按下鼠标 = 开始点击 / 拖拽：取消还在计时的唤出，绝不在选中目标之后弹条。
            hotZoneHovered_ = false;
            revealTimer_->stop();
        } else if (event->type() == QEvent::Leave && autoHideActive()) {
            hotZoneHovered_ = false;
            revealTimer_->stop();
            if (!isHidden() && !hideTimer_->isActive())
                hideTimer_->start(kHideDelayMs);
        }
    } else if (watched == this && event->type() == QEvent::LayoutRequest) {
        relayout();
    }
    return QWidget::eventFilter(watched, event);
}

void ScreenOverlayBar::enterEvent(QEnterEvent *event)
{
    hideTimer_->stop();
    revealTimer_->stop();
    QWidget::enterEvent(event);
}

void ScreenOverlayBar::leaveEvent(QEvent *event)
{
    if (autoHideActive() && !isHidden() && !hideTimer_->isActive())
        hideTimer_->start(kHideDelayMs);
    QWidget::leaveEvent(event);
}

// 条上右键什么都不做，但**必须吃掉**该事件。
//
// 不是「保留一个空槽」凑数：Qt 里未处理的上下文菜单事件会冒泡给父控件，而条的父控件
// 正是画面控件 —— 不吞就会在远端弹出一个右键菜单（与下面「点条 = 点远端」同一类问题）。
void ScreenOverlayBar::contextMenuEvent(QContextMenuEvent *event)
{
    event->accept();
}

// ---------------------------------------------------------------------------
// 「点条 = 点远端」的防线
//
// 下面这组覆写每个都只有一句 `event->accept()`，看着像废话，其实是**必需的**：
// QWidget 对鼠标 / 键盘事件的默认实现一律 `ignore()`，而 Qt 对**未处理**的这两类
// 事件会**向上传播给父控件** —— 条的父控件正是画面控件，于是：
// · 点条上的空白处 -> 画面控件收到 mousePress -> 转发给远端（等于点了一下远端）
// · 按 Esc / 任意键 -> 画面控件收到 keyPress -> 转发给远端（还顺手敲一次令牌门）
//
// 这不是理论风险：`tests/test_mainwindow_ui.cpp` 的
// `overlayBarDoesNotForwardInputToRemote` 第一版跑出来，5 次模拟点击**全部**
// 冒泡到了画面控件。只把条做成独立子控件是**不够的**，还得让它把事件吃掉。
//
// 条上按钮（子控件）的点击不受影响：Qt 的命中测试会先把事件交给按钮，
// 根本轮不到条自己。
// ---------------------------------------------------------------------------
void ScreenOverlayBar::mousePressEvent(QMouseEvent *event)       { event->accept(); }
void ScreenOverlayBar::mouseReleaseEvent(QMouseEvent *event)     { event->accept(); }
void ScreenOverlayBar::mouseDoubleClickEvent(QMouseEvent *event)
{
    event->accept();
    emit doubleClicked();   // 落在标题区（按钮是子控件，它们的双击到不了这里）
}
void ScreenOverlayBar::mouseMoveEvent(QMouseEvent *event)        { event->accept(); }
void ScreenOverlayBar::wheelEvent(QWheelEvent *event)            { event->accept(); }
void ScreenOverlayBar::keyPressEvent(QKeyEvent *event)           { event->accept(); }
void ScreenOverlayBar::keyReleaseEvent(QKeyEvent *event)         { event->accept(); }

void ScreenOverlayBar::paintEvent(QPaintEvent *)
{
    const lanrdp::theme::Colors &c = lanrdp::theme::colors();

    QPainter p(this);

    // 不透明度按主题取（见 theme::overlayBarAlpha）：深色留一点画面透出来，
    // 浅色几乎盖实，否则会糊成一块脏灰。
    QColor background = selected_ ? c.overlayBarSelected : c.overlayBar;
    background.setAlpha(lanrdp::theme::overlayBarAlpha(selected_));
    p.fillRect(rect(), background);

    // 选中态：左侧一小段强调色竖条。
    // 不用「整条底边画一条 2px 横线」—— 条宽能到 1600+ 像素，一条贯穿全宽的
    // 饱和蓝线在深色画面上比画面本身还抢眼，看起来像个装饰条而不是选中标记。
    if (selected_)
        p.fillRect(0, (height() - 14) / 2, 3, 14, c.accent);

    // 底边一条淡分隔线：条与画面之间需要一个终止符，否则它看起来像画面内容。
    p.setPen(c.border);
    p.drawLine(0, height() - 1, width(), height() - 1);

    // 状态点（7px）。画在标题左侧那 8px 留白里，与选中竖条（x=0..3）不重叠。
    QColor dot;
    switch (status_) {
    case Status::Connected:    dot = c.success;    break;
    case Status::Reconnecting: dot = c.warning;    break;
    case Status::Disconnected: dot = c.danger;     break;
    case Status::Idle:         dot = c.textMuted;  break;
    }
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(dot);
    p.drawEllipse(QPointF(9.0, height() / 2.0), 3.5, 3.5);
}

} // namespace lanrdp
