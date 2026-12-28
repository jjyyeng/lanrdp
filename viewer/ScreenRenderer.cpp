#include "viewer/ScreenRenderer.h"

#include "protocol/InputEvent.h"
#include "ui/Theme.h"
#include "viewer/KeyMap.h"

#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDropEvent>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QUrl>
#include <QWheelEvent>

namespace lanrdp {

namespace {

// 把像素坐标按 [origin, origin+size-1] 线性映射到 0..65535 并钳制。
quint16 normalizeAxis(int pixel, int origin, int size)
{
    if (size <= 1)
        return 0;

    qint64 scaled = (static_cast<qint64>(pixel) - origin) * 65535 / (size - 1);
    if (scaled < 0)
        scaled = 0;
    if (scaled > 65535)
        scaled = 65535;
    return static_cast<quint16>(scaled);
}

// 同一个物理键的另一套虚拟键码：小键盘 ↔ 主键盘。
//
// 为什么需要它：按下时戴着 `KeypadModifier`、映射成 VK_NUMPAD5；若按住期间
// NumLock 被切掉，抬起时的修饰符没了、映射成 '5'(0x35)。按 vk 记账就找不到
// 那笔按下 ⇒ 抬起被吞 ⇒ 远端那个键永久按下（用户视角：键盘坏了）。
// 抬起时用这个函数反查一次，把账销在**按下时**那个码上。
int alternateVk(int vk)
{
    // 小键盘 0-9 ↔ 主键盘 0-9
    if (vk >= 0x60 && vk <= 0x69)
        return 0x30 + (vk - 0x60);
    if (vk >= 0x30 && vk <= 0x39)
        return 0x60 + (vk - 0x30);

    // 运算符键：小键盘码 ↔ OEM 码（VK_MULTIPLY 没有主键盘对应，* 是 Shift+8）
    switch (vk) {
    case 0x6B: return 0xBB;   // VK_ADD      ↔ VK_OEM_PLUS
    case 0x6D: return 0xBD;   // VK_SUBTRACT ↔ VK_OEM_MINUS
    case 0x6E: return 0xBE;   // VK_DECIMAL  ↔ VK_OEM_PERIOD
    case 0x6F: return 0xBF;   // VK_DIVIDE   ↔ VK_OEM_2（/）
    case 0xBB: return 0x6B;
    case 0xBD: return 0x6D;
    case 0xBE: return 0x6E;
    case 0xBF: return 0x6F;
    default:   return 0;
    }
}

// 修饰键（Shift / Ctrl / Alt / Win，含左右变体）不参与长按连发：
// 真实键盘按住它们不会产生自动重复；给 Win 发重复更会让被控端不停收到 Win 按下
//（开始菜单乱弹、Win 快捷键反复触发，2026-12-25 真机日志 `vk=0x5c` 连发 30 次）。
bool isModifierVk(std::uint16_t vk)
{
    switch (vk) {
    case 0x10:   // VK_SHIFT
    case 0x11:   // VK_CONTROL
    case 0x12:   // VK_MENU（Alt）
    case 0x5B:   // VK_LWIN
    case 0x5C:   // VK_RWIN
    case 0xA0:   // VK_LSHIFT
    case 0xA1:   // VK_RSHIFT
    case 0xA2:   // VK_LCONTROL
    case 0xA3:   // VK_RCONTROL
    case 0xA4:   // VK_LMENU
    case 0xA5:   // VK_RMENU
        return true;
    default:
        return false;
    }
}

} // namespace

// 长按重复：起始延迟（按住多久开始连发）与连发间隔（约 30 次/秒）。
constexpr int kKeyRepeatDelayMs    = 500;
constexpr int kKeyRepeatIntervalMs = 33;

ScreenRenderer::ScreenRenderer(QWidget *parent)
    : QWidget(parent)
{
    setMinimumSize(320, 240);
    setAutoFillBackground(false);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    // 输入采集所需：跟踪移动（无需按键按住也能收到 mouseMove），
    // 且点击后能拿到键盘焦点。
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);

    // 接受本地文件拖拽：拖到画面区即发送。
    setAcceptDrops(true);

    // 长按重复：先单发等起始延迟，之后改为周期连发（见 handleKeyEvent）。
    repeatTimer_.setSingleShot(true);
    connect(&repeatTimer_, &QTimer::timeout, this, [this]() {
        if (repeatToken_ == 0 || !pressedKeys_.contains(repeatToken_)) {
            stopKeyRepeat();
            return;
        }
        if (repeatSent_ == 0) {
            writeLog(QStringLiteral("长按连发：开始 vk=0x%1 ext=%2，间隔 %3 ms")
                         .arg(repeatVk_, 0, 16)
                         .arg(repeatExtended_ ? 1 : 0)
                         .arg(kKeyRepeatIntervalMs));
        }
        ++repeatSent_;
        emit keyChanged(static_cast<int>(repeatVk_), true, repeatExtended_);
        repeatTimer_.setSingleShot(false);
        repeatTimer_.setInterval(kKeyRepeatIntervalMs);
        repeatTimer_.start();
    });
}

void ScreenRenderer::setLogSink(std::function<void(const QString &)> sink)
{
    logSink_ = std::move(sink);
}

void ScreenRenderer::writeLog(const QString &line)
{
    if (logSink_)
        logSink_(line);
}

void ScreenRenderer::beginKeyRepeat(std::uint32_t token, std::uint16_t vk, bool extended)
{
    repeatToken_    = token;
    repeatVk_       = vk;
    repeatExtended_ = extended;
    repeatSent_     = 0;
    repeatElapsed_.start();
    repeatTimer_.setSingleShot(true);
    repeatTimer_.setInterval(kKeyRepeatDelayMs);
    repeatTimer_.start();
    writeLog(QStringLiteral("长按：按下 vk=0x%1 ext=%2，%3 ms 后开始连发")
                 .arg(vk, 0, 16)
                 .arg(extended ? 1 : 0)
                 .arg(kKeyRepeatDelayMs));
}

void ScreenRenderer::stopKeyRepeat()
{
    if (repeatToken_ != 0) {
        writeLog(QStringLiteral("长按：停止 vk=0x%1，连发 %2 次，持续 %3 ms")
                     .arg(repeatVk_, 0, 16)
                     .arg(repeatSent_)
                     .arg(repeatElapsed_.isValid() ? repeatElapsed_.elapsed() : 0));
    }
    repeatTimer_.stop();
    repeatToken_    = 0;
    repeatVk_       = 0;
    repeatExtended_ = false;
    repeatSent_     = 0;
    repeatElapsed_.invalidate();
}

void ScreenRenderer::setFrame(const QImage &frame)
{
    if (frame.isNull())
        return;
    const QRect before = pictureRect();
    frame_ = frame;
    if (pictureRect() != before)
        emit pictureRectChanged();
    update();
}

void ScreenRenderer::clear()
{
    const QRect before = pictureRect();
    frame_ = QImage();
    resetRemoteCursor();
    if (pictureRect() != before)
        emit pictureRectChanged();
    update();
}

void ScreenRenderer::setSmoothScaling(bool smooth)
{
    smooth_ = smooth;
    update();
}

void ScreenRenderer::setInputEnabled(bool enabled)
{
    if (inputEnabled_ == enabled)
        return;
    inputEnabled_ = enabled;

    if (enabled) {
        setFocus(Qt::OtherFocusReason);
        updateLocalCursorShape();
    } else {
        unsetCursor();
        // 关掉采集前先把按住的东西全松开 —— 否则远端那个键**永久按下**。
        // 放在这里（而不是调用方）是为了让「谁关的开关」都不必记得补。
        releaseAllPressed();
    }

    update();   // 提示层随开关出现 / 消失
}

// 本格有没有远端可操作。预览格置 false 后：不再画「点击画面即可操作对方电脑」，
// 点击也不再上报「请打开键鼠开关」。
void ScreenRenderer::setInputHintEnabled(bool enabled)
{
    if (inputHintEnabled_ == enabled)
        return;
    inputHintEnabled_ = enabled;
    update();   // 提示层可能因此出现 / 消失
}

// 补发全部抬起。顺序：先鼠标键、再键盘（与「先松手再松键」的直觉一致）。
// 幂等：集合为空时什么也不发。
void ScreenRenderer::releaseAllPressed()
{
    const QSet<int> buttons = pressedButtons_;
    pressedButtons_.clear();
    for (const int button : buttons)
        emit mouseButtonChanged(button, false, lastNx_, lastNy_);

    const QSet<std::uint32_t> keys = pressedKeys_;
    pressedKeys_.clear();
    stopKeyRepeat();
    for (const std::uint32_t token : keys)
        emit keyChanged(static_cast<int>(pressedKeyVk(token)), false, pressedKeyIsExtended(token));
}

// 无画面时的提示文案（控制端「等待远程画面…」/ 被控端「预览已关闭」）。
void ScreenRenderer::setIdleText(const QString &text)
{
    if (idleText_ == text)
        return;
    idleText_ = text;
    if (frame_.isNull())
        update();   // 只有当前确实没画面时才需要重绘
}

// 把「最后一帧」标灰。
// 刻意**不清画面** —— 断线后用户还想看清远端断线前是什么样子（停在登录框？
// 卡在某个对话框？），清成黑的等于把唯一线索也删了。
void ScreenRenderer::setStale(bool on)
{
    if (stale_ == on)
        return;
    stale_ = on;
    updateLocalCursorShape();
    if (!frame_.isNull())
        update();   // 没画面时叠的层也画不出来，不必重绘
}

bool ScreenRenderer::remoteCursorDrawable() const
{
    return !stale_ && !curtained_ && remoteCursorVisible_ && !remoteCursorShape_.isNull()
           && remoteCursorNormW_ > 0 && remoteCursorNormH_ > 0;
}

void ScreenRenderer::setCurtained(bool on)
{
    if (curtained_ == on)
        return;
    curtained_ = on;
    updateLocalCursorShape();
    update();
}

void ScreenRenderer::updateLocalCursorShape()
{
    // 未启用输入时由 setInputEnabled 负责 unsetCursor：这里别把系统箭头改掉。
    if (!inputEnabled_)
        return;
    if (remoteCursorDrawable())
        setCursor(Qt::BlankCursor);
    else
        setCursor(Qt::ArrowCursor);   // 远端光标可画时藏本机，否则用普通箭头（不用十字）
}

void ScreenRenderer::setRemoteCursorPos(bool visible, quint16 nx, quint16 ny)
{
    if (remoteCursorVisible_ == visible && remoteCursorNx_ == nx && remoteCursorNy_ == ny)
        return;
    remoteCursorVisible_ = visible;
    remoteCursorNx_      = nx;
    remoteCursorNy_      = ny;
    updateLocalCursorShape();
    update();
}

void ScreenRenderer::setRemoteCursorShape(const QImage &shape, quint16 normW, quint16 normH)
{
    if (shape.isNull() || normW == 0 || normH == 0) {
        remoteCursorShape_ = QImage();
        remoteCursorNormW_ = 0;
        remoteCursorNormH_ = 0;
    } else {
        remoteCursorShape_ = shape;
        remoteCursorNormW_ = normW;
        remoteCursorNormH_ = normH;
    }
    updateLocalCursorShape();
    update();
}

void ScreenRenderer::resetRemoteCursor()
{
    if (remoteCursorVisible_ || remoteCursorNx_ != 0 || remoteCursorNy_ != 0
        || !remoteCursorShape_.isNull() || remoteCursorNormW_ != 0 || remoteCursorNormH_ != 0) {
        remoteCursorVisible_ = false;
        remoteCursorNx_      = 0;
        remoteCursorNy_      = 0;
        remoteCursorShape_   = QImage();
        remoteCursorNormW_   = 0;
        remoteCursorNormH_   = 0;
        updateLocalCursorShape();
        update();
    }
}

QRect ScreenRenderer::remoteCursorRect(const QRect &target, quint16 nx, quint16 ny,
                                       quint16 normW, quint16 normH)
{
    if (!target.isValid() || target.width() <= 0 || target.height() <= 0
        || normW == 0 || normH == 0)
        return QRect();

    const int left = target.left() + int(qRound(qreal(nx) * target.width() / 65535.0));
    const int top  = target.top() + int(qRound(qreal(ny) * target.height() / 65535.0));
    const int w    = qMax(1, int(qRound(qreal(normW) * target.width() / 65535.0)));
    const int h    = qMax(1, int(qRound(qreal(normH) * target.height() / 65535.0)));
    return QRect(left, top, w, h);
}

void ScreenRenderer::setStaleText(const QString &text)
{
    if (staleText_ == text)
        return;
    staleText_ = text;
    if (stale_ && !frame_.isNull())
        update();
}

QRect ScreenRenderer::scaledTargetRect(const QSize &frameSize, const QSize &widgetSize)
{
    if (!frameSize.isValid() || frameSize.isEmpty()
        || widgetSize.width() <= 0 || widgetSize.height() <= 0) {
        return QRect();
    }

    const qreal scale = qMin(static_cast<qreal>(widgetSize.width()) / frameSize.width(),
                             static_cast<qreal>(widgetSize.height()) / frameSize.height());

    const int width  = qMax(1, static_cast<int>(frameSize.width() * scale));
    const int height = qMax(1, static_cast<int>(frameSize.height() * scale));

    return QRect((widgetSize.width() - width) / 2, (widgetSize.height() - height) / 2, width, height);
}

QRect ScreenRenderer::pictureRect() const
{
    if (frame_.isNull())
        return QRect();
    return scaledTargetRect(frame_.size(), size());
}

bool ScreenRenderer::mapToNormalized(const QPoint &widgetPos,
                                     const QSize  &frameSize,
                                     const QSize  &widgetSize,
                                     quint16      *nx,
                                     quint16      *ny)
{
    if (!nx || !ny)
        return false;

    const QRect target = scaledTargetRect(frameSize, widgetSize);
    if (!target.isValid() || target.width() <= 0 || target.height() <= 0)
        return false;

    *nx = normalizeAxis(widgetPos.x(), target.left(), target.width());
    *ny = normalizeAxis(widgetPos.y(), target.top(), target.height());
    return true;
}

QString ScreenRenderer::firstLocalFile(const QMimeData *mime)
{
    if (!mime || !mime->hasUrls())
        return QString();

    const QList<QUrl> urls = mime->urls();
    for (const QUrl &url : urls) {
        // 跳过 http(s) 之类的远程 URL：它们不是可发送的本地文件。
        if (!url.isLocalFile())
            continue;

        const QString path = url.toLocalFile();
        if (!path.isEmpty())
            return path;
    }
    return QString();
}

void ScreenRenderer::dragEnterEvent(QDragEnterEvent *event)
{
    // 只有「拖进了本地文件」才接受；纯文本 / URL 拖拽不接管，
    // 否则会把普通拖放也吃进来。
    if (firstLocalFile(event->mimeData()).isEmpty()) {
        event->ignore();
        return;
    }

    event->acceptProposedAction();
    dropActive_ = true;
    update();
}

void ScreenRenderer::dragLeaveEvent(QDragLeaveEvent *event)
{
    event->accept();
    if (dropActive_) {
        dropActive_ = false;
        update();
    }
}

void ScreenRenderer::dropEvent(QDropEvent *event)
{
    const QString path = firstLocalFile(event->mimeData());

    if (dropActive_) {
        dropActive_ = false;
        update();
    }

    if (path.isEmpty()) {
        event->ignore();
        return;
    }

    event->acceptProposedAction();
    emit fileDropped(path);
}

void ScreenRenderer::changeEvent(QEvent *event)
{
    if (event->type() == QEvent::LanguageChange)
        update();
    QWidget::changeEvent(event);
}

void ScreenRenderer::paintEvent(QPaintEvent *)
{
    const lanrdp::theme::Colors &c = lanrdp::theme::colors();

    QPainter painter(this);
    painter.fillRect(rect(), c.canvas);

    if (frame_.isNull()) {
        // 空态文字用「说明文字」那一档：它比正文弱，但仍要能一眼读出来 ——
        // 这是用户打开软件看到的第一句话。
        painter.setPen(c.textSecondary);
        painter.drawText(rect(), Qt::AlignCenter, idleText_);
    } else {
        const QRect target = scaledTargetRect(frame_.size(), size());
        if (target.isValid()) {
            // 缩小 / 放大一律开平滑（除非总开关被关掉）：最近邻会把汉字笔画
            // 断成碎块、1px 线断续，这个代价不值得省，绘制开销由 bench 兜底。
            painter.setRenderHint(QPainter::SmoothPixmapTransform, smooth_);
            painter.drawImage(target, frame_);

            if (curtained_) {
                // 对方开了隐私遮挡：整块盖黑（不只是压暗），并说明原因 ——
                // 否则用户会以为断线 / 花屏。压掉下面的灰显 / 接管 / 点此开启提示
                // 与远端光标：遮挡期间画面里没有任何远端内容可看。
                painter.fillRect(target, Qt::black);
                painter.setPen(QColor(235, 205, 130));
                painter.drawText(target, Qt::AlignCenter, tr("对方已开启隐私遮挡"));
            } else if (stale_) {
                // 最后一帧 —— 压一层暗色 + 明说状态，别让人以为只是画面卡住了。
                painter.fillRect(target, QColor(0, 0, 0, 150));
                painter.setPen(QColor(235, 205, 130));
                painter.drawText(target, Qt::AlignCenter, staleText_);
            } else if (inputEnabled_) {
                // 明确提示「此刻你的键鼠正在操作远端」，避免误操作。
                // ⚠️ 文案必须与实现一致：`viewer/KeyMap.cpp` 只覆盖**常用键**（含
                // 媒体键 / F13–F24），但 IME 组字（中文输入法起字）不走它 ——
                // 那类输入要经悬浮条上的「发送文字」走文本直送帧。
                // 映射不出来的键会被**本地丢弃**（不是发给被控端）。所以不能写「所有按键」。
                // 但确实没有「本地快捷键截获」：连 Escape 也照发（唯一的例外是
                // 占满态下的 Esc，由 RemoteView 本地消费）。
                // 想整体停在本机请用【设置…】里的键鼠总开关。
                painter.setPen(QColor(120, 220, 120));
                painter.drawText(target.adjusted(6, 4, -6, 0),
                                 Qt::AlignTop | Qt::AlignLeft,
                                 tr("● 键鼠已接管，操作会发送到对方"));
            } else if (inputHintVisible()) {
                // 反向提示：**有画面但键鼠没开**。这时输入会被静默丢弃，
                // 用户只看得到「已获得输入权」却点什么都没反应 —— 必须说出来，
                // 并且给一个「点这里就能开」的出口。
                // ⚠️ 只在有画面时画：空态已有 idleText_，再叠一层会打架。
                painter.fillRect(target, QColor(0, 0, 0, 90));
                painter.setPen(QColor(240, 220, 150));
                painter.drawText(target, Qt::AlignCenter,
                                 tr("点击画面，即可控制对方电脑"));
            }

            // 远端光标叠在画面与提示之上：位置 / 尺寸按同一归一化口径还原到 target。
            if (remoteCursorDrawable()) {
                const QRect cursorRect = remoteCursorRect(target, remoteCursorNx_, remoteCursorNy_,
                                                          remoteCursorNormW_, remoteCursorNormH_);
                if (cursorRect.isValid()) {
                    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
                    painter.drawImage(cursorRect, remoteCursorShape_);
                }
            }
        }
    }

    if (dropActive_) {
        // 拖拽悬停中：描一圈高亮，告诉用户「可以放这里」
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(QColor(120, 200, 255), 3, Qt::DashLine));
        painter.drawRect(rect().adjusted(2, 2, -3, -3));
    }
}

// 画面坐标 -> 归一化坐标并记下「最后一次位置」。没画面 / 尺寸非法时返回 false。
bool ScreenRenderer::emitMove(const QPoint &widgetPos)
{
    quint16 nx = 0;
    quint16 ny = 0;
    if (!mapToNormalized(widgetPos, frame_.size(), size(), &nx, &ny))
        return false;
    lastNx_ = nx;
    lastNy_ = ny;
    emit mouseMoved(nx, ny);
    return true;
}

void ScreenRenderer::mouseMoveEvent(QMouseEvent *event)
{
    if (!inputEnabled_) {
        QWidget::mouseMoveEvent(event);
        return;
    }

    emitMove(event->position().toPoint());
    event->accept();
}

void ScreenRenderer::mousePressEvent(QMouseEvent *event)
{
    if (!inputEnabled_) {
        // 未启用时，画面上那层「点此开启」提示是可以点的 —— 这就是那个出口。
        // 仍然要记下位置：开启后第一次点击的落点就是这里（否则会打到远端旧光标处）。
        if (inputHintVisible()) {
            emitMove(event->position().toPoint());
            setFocus(Qt::MouseFocusReason);   // 让它能接住随后的键盘
            event->accept();
            emit inputEnableRequested();
            return;
        }

        // 本格没有远端可操作（本机预览格）：那层提示根本没画，点击也没有下游。
        // 就地消化 —— 否则会顺着「点提示 = 开总开关」那条路把整个窗口的键鼠
        // 交给一个没有连接的渲染器，本机点击原地消失。
        event->accept();
        return;
    }

    setFocus(Qt::MouseFocusReason);  // 点一下画面即取得键盘焦点
    emitMove(event->position().toPoint());   // 先落点，再按键（顺序反了会打在旧位置）
    pressedButtons_.insert(static_cast<int>(event->button()));
    emit mouseButtonChanged(static_cast<int>(event->button()), true, lastNx_, lastNy_);
    event->accept();
}

void ScreenRenderer::mouseReleaseEvent(QMouseEvent *event)
{
    // ⚠️ 抬起**不受开关门控**：关掉开关后用户松手，这个抬起仍然要发出去，
    // 否则远端那个键会永久按下（这正是「远端卡键」这条缺陷的另一半）。
    if (!inputEnabled_ && !pressedButtons_.contains(static_cast<int>(event->button()))) {
        QWidget::mouseReleaseEvent(event);
        return;
    }

    pressedButtons_.remove(static_cast<int>(event->button()));
    emit mouseButtonChanged(static_cast<int>(event->button()), false, lastNx_, lastNy_);
    event->accept();
}

void ScreenRenderer::wheelEvent(QWheelEvent *event)
{
    if (!inputEnabled_) {
        QWidget::wheelEvent(event);
        return;
    }

    emitMove(event->position().toPoint());   // 滚轮也要落在当前光标处
    const int delta = event->angleDelta().y();
    if (delta != 0)
        emit mouseWheel(delta, lastNx_, lastNy_);

    event->accept();
}

// 按下落地（Qt 事件路径与 raw-key 路径共用）。
// 修饰键（Win / Ctrl / Alt / Shift）只按下 / 抬起各发一次，不进连发定时器
//（见 isModifierVk）—— 钩子吞掉 Win 后一样走这里，不能另开一条不带门控的捷径。
void ScreenRenderer::pressKey(std::uint16_t vk, bool extended)
{
    const std::uint32_t token = pressedKeyToken(vk, extended);
    pressedKeys_.insert(token);
    emit keyChanged(static_cast<int>(vk), true, extended);
    if (!isModifierVk(vk))
        beginKeyRepeat(token, vk, extended);
}

bool ScreenRenderer::winKeyHeld() const
{
    for (const std::uint32_t token : pressedKeys_) {
        const std::uint16_t v = pressedKeyVk(token);
        if (v == 0x5Bu || v == 0x5Cu)   // VK_LWIN / VK_RWIN
            return true;
    }
    return false;
}

bool ScreenRenderer::handleRawKey(std::uint16_t vk, bool extended, bool pressed)
{
    if (vk == 0)
        return false;

    const std::uint32_t token = pressedKeyToken(vk, extended);

    if (!pressed) {
        // 抬起不受门控（与 Qt 路径一致）；但要先确认这笔按下是我们记过的。
        if (!pressedKeys_.contains(token))
            return false;
        pressedKeys_.remove(token);
        if (token == repeatToken_)
            stopKeyRepeat();
        emit keyChanged(static_cast<int>(vk), false, extended);
        return true;
    }

    if (!inputEnabled_)
        return false;

    pressKey(vk, extended);
    return true;
}

bool ScreenRenderer::handleKeyEvent(QKeyEvent *event, bool pressed)
{
    // Windows 桌面版 Qt 在系统自动重复时，会在每个重复 KeyPress 之前补发一个
    // isAutoRepeat() 的 KeyRelease（不是真的松手）。必须在这里吞掉：否则系统重复
    // 一启动（约 500 ms）就会销掉按键并停掉连发，表现为长按只出 2 个字符。
    if (!pressed && event->isAutoRepeat())
        return true;

    // ⚠️ 抬起（pressed == false）**不受开关门控**：关掉开关后用户松手，
    // 这个抬起仍要发出去，否则远端那个键永久按下。
    // 判据用「这个键是不是我们记着按下的」—— 没记过的抬起没必要发（也免得凭空造事件）。
    //
    // ⚠️ 记账单位是「复合键」（vk + 扩展位），不是裸 vk：左右 Ctrl 共用 0x11，
    // 只按 vk 记的话，同时按住左右 Ctrl 再松开其中一个，另一个会被当成也松了。
    const KeyMapping map = mapKeyEvent(event->key(), event->modifiers(), event->nativeScanCode());
    const std::uint16_t vk    = map.vk;
    const std::uint32_t token = pressedKeyToken(vk, map.extended);

    if (!pressed) {
        if (vk != 0 && pressedKeys_.contains(token)) {
            pressedKeys_.remove(token);
            if (token == repeatToken_)
                stopKeyRepeat();
            emit keyChanged(static_cast<int>(vk), false, map.extended);
            return true;
        }

        // 按住期间 NumLock 被切：抬起映射成了另一个码（小键盘 ↔ 主键盘），
        // 按 vk 找不到那笔按下。这里反查一次，把账销在**按下时**那个 vk 上 ——
        // 否则抬起被吞，远端那个键永久按下。
        // 按 vk 在集合里找（不比对扩展位），并用**记账时**那一位发抬起。
        const int alt = alternateVk(static_cast<int>(vk));
        if (alt != 0) {
            // 遍历副本：下面会在循环里删元素
            const QSet<std::uint32_t> recorded = pressedKeys_;
            for (const std::uint32_t token0 : recorded) {
                if (pressedKeyVk(token0) != static_cast<std::uint16_t>(alt))
                    continue;
                pressedKeys_.remove(token0);
                if (token0 == repeatToken_)
                    stopKeyRepeat();
                emit keyChanged(alt, false, pressedKeyIsExtended(token0));
                return true;
            }
        }

        return inputEnabled_;   // 没记过的抬起：开关关着就当没看见
    }

    if (!inputEnabled_)
        return false;

    // 不支持的键交给上层（例如留着以后做本地快捷键）。
    // ⚠️ 这条必须排在 autoRepeat 之前：否则首次按下冒泡、长按重复却被吞，
    // 同一颗键前后不一致（上层看到「按下」，却拿不到重复）。
    if (vk == 0)
        return false;

    // Win+L（只锁本机、不误锁远端）：Win 被捕获按住期间按 L 时，本机锁屏由系统在
    // 更底层直接完成（钩子拦不住，2026-12-28 真机实证），但这里不能再把 L 转发给
    // 被控端 —— 否则远端也一起锁屏、画面断流。L 只在本机消费，按下 / 抬起均不记账、
    // 不发 keyChanged（未记账的抬起走上面「没记过的抬起」分支，同样不会外发）。
    if (vk == 0x4Cu && winKeyHeld())   // 0x4C = VK_L（与 Qt::Key_L 映射一致）
        return true;

    // 系统 autoRepeat 按下：吞掉，不再直接转发 —— 连发统一由本控件的重复定时器
    // 驱动（不依赖系统是否送 autoRepeat 事件、速率也不随控制端键盘设置漂移；
    // 同时转发会和定时器叠成双倍）。
    if (event->isAutoRepeat())
        return true;

    pressKey(vk, map.extended);
    return true;
}

void ScreenRenderer::keyPressEvent(QKeyEvent *event)
{
    if (handleKeyEvent(event, true))
        return;
    QWidget::keyPressEvent(event);
}

void ScreenRenderer::keyReleaseEvent(QKeyEvent *event)
{
    if (handleKeyEvent(event, false))
        return;
    QWidget::keyReleaseEvent(event);
}

void ScreenRenderer::focusOutEvent(QFocusEvent *event)
{
    // 只在「本窗口失去激活」时补发（ActiveWindowFocusReason）：
    //   · 按 Win：先收到 KeyPress，随即本机开始菜单抢走激活 —— Win 的 KeyRelease
    //     送到开始菜单、本控件永远收不到 ⇒ 被控端 Win 一直按着，再按 D 就是 Win+D
    //    （真机 2026-12-25 复现）；
    //   · Alt+Tab / 点到别的程序同理，该键的抬起也会丢。
    // ⚠️ 不能对所有失焦都补：点悬浮条（MouseFocusReason）和菜单栏（MenuBarFocusReason）
    //    只是窗口内焦点移动，用户可能还按着键；Alt 另有 ModifierKeyGuard 转发抬起。
    if (event->reason() == Qt::ActiveWindowFocusReason)
        releaseAllPressed();
    QWidget::focusOutEvent(event);
}

} // namespace lanrdp
