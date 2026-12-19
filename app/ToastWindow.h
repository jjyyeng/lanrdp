#pragma once

#include <QRect>
#include <QString>
#include <QWidget>

#include <functional>

class QTimer;

namespace lanrdp {

// 接收完成 / 后台运行这类提示用的自绘小窗。
//
// 为什么不走系统托盘气泡：Windows 11 上 `Shell_NotifyIcon(NIF_INFO)` 已被弃用，
// 实测机器上系统通知设置全开、独立 WinForms 对照也弹不出来 —— 「收到了文件」
// 这种提示不能押在系统外壳上。改成自己画一块，任何通知设置下都能显示。
//
// 三条约束：
// · 置顶 + 不抢焦点（`WA_ShowWithoutActivating` / `WindowDoesNotAcceptFocus`）：
//   被控端正在被操作时弹一下，不该把用户的输入焦点带走；
// · 不挂在主窗口下面：主窗口收进托盘被隐藏时它照样能弹；
// · 配色在绘制时取 `theme::colors()`，深浅主题切换立刻生效。
class ToastWindow : public QWidget
{
    Q_OBJECT

public:
    explicit ToastWindow(QWidget *parent = nullptr);

    // 诊断日志出口（可空）。MainWindow 接到应用日志，真机排查提示窗是否真的显示。
    void setLogSink(std::function<void(const QString &)> sink);

    // 在屏幕右下角显示一条提示；已显示时替换内容并重新计时。
    void showToast(const QString &title, const QString &body);

    // 主动收起（点击窗口也走这里）。
    void dismiss();

    // 自动消失时长（毫秒）。默认 6000；0 = 不自动消失（测试用）。
    void setAutoHideMs(int ms);
    int autoHideMs() const { return autoHideMs_; }

    QString title() const { return title_; }
    QString body() const { return body_; }

    // 主题切换后重画（颜色是绘制时取的，这里只需触发一次重绘）。
    void applyTheme();

signals:
    void dismissed();

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;

private:
    void relayout();
    void writeLog(const QString &line);

    QString title_;
    QString body_;
    QRect   titleRect_;
    QRect   bodyRect_;
    QTimer *hideTimer_  = nullptr;
    int     autoHideMs_ = 6000;
    std::function<void(const QString &)> logSink_;
};

} // namespace lanrdp
