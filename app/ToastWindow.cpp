#include "app/ToastWindow.h"

#include "ui/Theme.h"

#include <QFontMetrics>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QTimer>

namespace lanrdp {

namespace {

// 与悬浮条 / 对话框同一套逻辑像素口径：DPI 缩放由 Qt 负责，这里只给逻辑值。
constexpr int kToastWidth      = 360;
constexpr int kToastMargin     = 16;
constexpr int kToastPadding    = 14;
constexpr int kToastRadius     = 10;
constexpr int kToastBarInset   = 12;
constexpr int kToastBarWidth   = 4;
constexpr int kToastBarGap     = 10;
constexpr int kToastMaxBodyLines = 4;
constexpr int kToastCalcHeight = 100000;   // boundingRect 量高用，不是真实尺寸

} // namespace

ToastWindow::ToastWindow(QWidget *parent)
    : QWidget(parent,
              Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                  | Qt::WindowDoesNotAcceptFocus)
{
    setObjectName(QStringLiteral("lanrdpToast"));
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::PointingHandCursor);

    hideTimer_ = new QTimer(this);
    hideTimer_->setSingleShot(true);
    connect(hideTimer_, &QTimer::timeout, this, [this]() {
        writeLog(QStringLiteral("提示窗：%1 ms 自动超时收起").arg(autoHideMs_));
        dismiss();
    });
}

void ToastWindow::setLogSink(std::function<void(const QString &)> sink)
{
    logSink_ = std::move(sink);
}

void ToastWindow::writeLog(const QString &line)
{
    if (logSink_)
        logSink_(line);
}

void ToastWindow::setAutoHideMs(int ms)
{
    autoHideMs_ = qMax(0, ms);
}

void ToastWindow::showToast(const QString &title, const QString &body)
{
    title_ = title;
    body_  = body;
    setAccessibleName(title_);
    setAccessibleDescription(body_);

    relayout();
    show();
    raise();
    update();

    const QScreen *screen = QGuiApplication::primaryScreen();
    writeLog(QStringLiteral("提示窗：已请求显示 screen=%1 avail=(%2,%3 %4x%5) dpr=%6 "
                            "geometry=(%7,%8 %9x%10) visible=%11 flags=0x%12 winId=0x%13")
                 .arg(screen ? screen->name() : QStringLiteral("<none>"))
                 .arg(screen ? screen->availableGeometry().x() : 0)
                 .arg(screen ? screen->availableGeometry().y() : 0)
                 .arg(screen ? screen->availableGeometry().width() : 0)
                 .arg(screen ? screen->availableGeometry().height() : 0)
                 .arg(screen ? screen->devicePixelRatio() : 1.0)
                 .arg(x()).arg(y()).arg(width()).arg(height())
                 .arg(isVisible() ? 1 : 0)
                 .arg(static_cast<quint32>(windowFlags()), 8, 16, QLatin1Char('0'))
                 .arg(winId(), 0, 16));

    if (autoHideMs_ > 0)
        hideTimer_->start(autoHideMs_);
    else
        hideTimer_->stop();
}

void ToastWindow::dismiss()
{
    const bool wasVisible     = isVisible();
    const bool timerWasActive = hideTimer_->isActive();
    const bool wasActive      = wasVisible || timerWasActive;
    hideTimer_->stop();
    hide();
    if (wasActive) {
        writeLog(QStringLiteral("提示窗：已收起（之前可见=%1 计时中=%2）")
                     .arg(wasVisible ? 1 : 0)
                     .arg(timerWasActive ? 1 : 0));
        emit dismissed();
    }
}

void ToastWindow::applyTheme()
{
    update();
}

void ToastWindow::relayout()
{
    const QScreen *screen = QGuiApplication::primaryScreen();
    const QRect available = screen ? screen->availableGeometry() : QRect(0, 0, 1280, 720);

    const int width    = qMin(kToastWidth, qMax(240, available.width() - 2 * kToastMargin));
    const int contentX = kToastBarInset + kToastBarWidth + kToastBarGap;
    const int contentW = qMax(80, width - contentX - kToastPadding);

    QFont titleFont = font();
    titleFont.setBold(true);
    const QFontMetrics titleFm(titleFont);
    const QFontMetrics bodyFm(font());

    const QRect titleBounds =
        titleFm.boundingRect(QRect(0, 0, contentW, kToastCalcHeight),
                             Qt::TextWordWrap, title_);
    const QRect bodyBounds =
        bodyFm.boundingRect(QRect(0, 0, contentW, kToastCalcHeight),
                            Qt::TextWordWrap, body_);

    int y = kToastPadding;
    if (!title_.isEmpty()) {
        const int titleH = qMin(titleBounds.height(), titleFm.lineSpacing() * 2);
        titleRect_ = QRect(contentX, y, contentW, titleH);
        y += titleH;
    } else {
        titleRect_ = QRect();
    }

    if (!body_.isEmpty()) {
        if (!title_.isEmpty())
            y += 6;
        const int bodyH = qMin(bodyBounds.height(), bodyFm.lineSpacing() * kToastMaxBodyLines);
        bodyRect_ = QRect(contentX, y, contentW, bodyH);
        y += bodyH;
    } else {
        bodyRect_ = QRect();
    }

    // 标题 / 正文都为空时也留一块「一行高」的可点击提示，不至于冒出一条 0 高的窗。
    const int height = qMax(kToastPadding * 2 + titleFm.lineSpacing(), y + kToastPadding);
    setFixedSize(width, height);

    // 右下角、让开任务栏（availableGeometry 已扣掉任务栏）；QRect 的 right/bottom 含端点。
    move(available.right() - width - kToastMargin + 1,
         available.bottom() - height - kToastMargin + 1);
}

void ToastWindow::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event);

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    const theme::Colors &c = theme::colors();

    // 半像素内缩让 1px 描边落在像素格上（不内缩会糊成 2px 灰边）。
    const QRectF bg = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    painter.setPen(QPen(c.borderStrong, 1.0));
    painter.setBrush(c.surface);
    painter.drawRoundedRect(bg, kToastRadius, kToastRadius);

    // 左侧强调条：窄竖条比整块描边更像「通知」，也不抢标题的注意力。
    const QRectF bar(kToastBarInset, kToastPadding, kToastBarWidth,
                     qMax(0, height() - 2 * kToastPadding));
    painter.setPen(Qt::NoPen);
    painter.setBrush(c.accent);
    painter.drawRoundedRect(bar, kToastBarWidth / 2.0, kToastBarWidth / 2.0);

    // 文字裁剪在自己的矩形里：极长的无空格路径不保证能在任何位置折行，
    // 不裁会画到窗框外面去。
    if (!title_.isEmpty()) {
        QFont titleFont = font();
        titleFont.setBold(true);
        painter.save();
        painter.setFont(titleFont);
        painter.setPen(c.textPrimary);
        painter.setClipRect(titleRect_);
        painter.drawText(titleRect_, Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, title_);
        painter.restore();
    }
    if (!body_.isEmpty()) {
        painter.save();
        painter.setFont(font());
        painter.setPen(c.textSecondary);
        painter.setClipRect(bodyRect_);
        painter.drawText(bodyRect_, Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, body_);
        painter.restore();
    }
}

void ToastWindow::mousePressEvent(QMouseEvent *event)
{
    // 点一下即收起；`WindowDoesNotAcceptFocus` 保证这一下不会把输入焦点抢走。
    event->accept();
    dismiss();
}

} // namespace lanrdp
