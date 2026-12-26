#pragma once

#include "protocol/AudioChunk.h"
#include "protocol/Cursor.h"
#include "protocol/Frame.h"
#include "protocol/InputEvent.h"
#include "protocol/ScreenControl.h"

#include <QElapsedTimer>
#include <QObject>
#include <QSize>
#include <QString>

#include <cstdint>

class QAbstractSocket;
class QImage;
class QTimer;

namespace lanrdp {

class AuthClient;
class DecoderWorker;
class FileReceiver;
class FileSendQueue;
class Session;

// 一条**控制端**连接的全部状态与生命周期。
//
// 来由：一控多（一个控制端连多台被控端）之前必须先能开多个连接实例 ——
// 而重构前 `MainWindow` 里控制端那组状态全是「唯一一份」语义（单个裸指针 `clientSession_`、
// 单份 decoder/FileSender/令牌状态/重连退避），且 `startConnect()` 第一句就是
// `teardownClient()`，所以「连第二台会先拆掉第一台」。本类把这些收拢成一个可多实例的对象。
// 与 `net/HostServer` 成对：**HostServer = 被控端的多会话**，**ClientConnection = 控制端的一条连接**。
//
// ⚠️ 边界：**只装「每条连接一份」的东西**。
// ✅ 进：`Session` / `AuthClient` / `DecoderWorker` / `FileSender` + 心跳定时器 + 重连定时器
// + 令牌状态（hasToken/tokenRequested）+ 退避计数 + 本次尝试计时 + 连接参数 + 收帧统计
// ❌ 不进：`ScreenRenderer`、进度条、按钮、剪贴板目标选择 —— 这些是 UI 与全局偏好，
// 不属于某条连接。通过信号 / setter 与上层交互。
// ⚠️ `inputEnabled_`（全局键鼠总开关）**本类自己也存一份**，但只是上层注入的**副本**：
// 真值在 `MainWindow`，变化时经 `setInputEnabled()` 同步过来（改开关要遍历所有连接）。
//
// 定时器**每连接一份**（不像被控端那样「统一定时器遍历 sessions_」）：
// 控制端的判死与退避天然按连接记，且连接数 ≤4，定时器开销可忽略。
//
// 日志：本类**不直接**调 MainWindow 的 log()，改发 `logMessage` 信号 ——
// 保持依赖方向单一（`net/` 不认识 `app/`）。
class ClientConnection : public QObject
{
    Q_OBJECT

public:
    explicit ClientConnection(QObject *parent = nullptr);
    ~ClientConnection() override;

    // 发起（重）连接；会先干净地拆掉上一轮。参数被记下供自动重连复用
    // （口令以前只活在输入框控件里，断线后无从取用）。
    //
    // `keepBackoff`：是否**保留**自动重连的退避计数。
    // 用户发起的新连接 / 手动重连传 false（默认）—— 退避从 1 倍基准重新起算；
    // 自动重连（onReconnectTimeout）必须传 true，否则每轮重连都把计数打回 0，
    // 退避退化成「永远 1 倍基准」。
    void connectTo(const QString &host, quint16 port, const QString &password,
                   bool keepBackoff = false);

    // 内核清理：停心跳 → 复位令牌 → 拆发送器/解码器/握手器/会话。
    // 刻意**不**停重连定时器 —— 断线清理紧接着就要靠它排下一次重连（见 teardown 注释）。
    // 幂等。
    void teardown();

    // 用户主动断开（界面【断开】）。语义 = 抑制重连 + 停退避 + 优雅关闭会话（若有）。
    // 会 emit `connectionLost()` 让上层复位界面 —— 含「重连待命、但已无活会话」这一种
    // （手工验证时捞出的「点【断开】界面不复位」bug）。
    void disconnectNow();

    // 用户点了某一格的【重连】—— 用记下的参数**立刻**再试一次
    // （顶掉在途退避、清零退避计数、清掉「用户主动断开」标记）。
    // 从没连过（没有记下的参数）时什么也不做。
    // 走的是与首次连接同一条路（`connectTo`），所以不需要第二套状态机。
    void reconnectNow();

    // ---- 控制端主动动作 ----
    // 发送文件。未就绪 / 文件不可读返回 false（FileSender 会再 emit 一次 fileFinished(false,…)）。
    bool sendFile(const QString &path);

    // 一批文件：**串行**发出（FileSender 一次只能传一个，撞上去会中止前一个）。
    // 后进队的文件在前一个 fileFinished 之后才开传；任何一个失败都清空剩余队列
    // —— 半批文件比明确失败更难解释（对端会一直等那几个永远不来的）。
    // 返回 false 表示「一个都发不了」（未就绪 / 本端不可用）。
    bool sendFiles(const QStringList &paths);

    // 把本机剪贴板里的这批文件发过去：先一帧 CLIPBOARD_FILES（清单，对端据此
    // 知道要凑几个），再把文件本身按 sendFiles 的规矩串行传。
    // 超过上限 / 名字过长 / 一个都发不了时返回 false 并写一条日志（「为什么没发」
    // 必须落到明面上，否则用户只看到按钮没反应）。
    bool sendClipboardFiles(const QStringList &paths);

    // 取消本端正在发送的文件：中止在途那份（对端随即收到 FILE_CANCEL 立刻清理半截文件）
    // 并清空这批队列。没在发送时什么也不做。
    void cancelFileSend();

    // 本端是否正在往外发送文件（队列里有在途那份）。
    bool sendingFiles() const;

    // 发送速率上限（字节/秒，0 = 不限；对在途传输立即生效）。
    void setSendRateLimitBytesPerSecond(quint64 bytesPerSec);

    // **下一次**文件传输会用的 id。取值从随机数起步、每次递增 —— 它只保证
    // 「同一连接内不重复」，不保证全局唯一（接收侧已按来源隔离，不再依赖这点）。
    // 暴露出来是为了让「下一笔是几号」可被日志与测试观察到。
    quint32 nextTransferId() const;

    // ---- 接收文件（被控端 → 控制端）----
    // 落到哪个目录。默认「下载」目录；上层可在连接前改（测试用临时目录）。
    void setReceiveDir(const QString &dir);
    QString receiveDir() const;

    // 发送一次输入事件。未持令牌时**用这次操作去申请一次令牌**（幂等，见 requestToken）。
    // force=true 时忽略全局键鼠开关（命令行自测用）。
    void sendInput(const InputEvent &event, bool force = false);

    // 发送一段文字（文本直送，协议 v7 INPUT_TEXT）：被控端按 UTF-16 码元直接注入，
    // 不经过对方输入法，中文 / 符号 / 任意 Unicode 都能进。
    // 前置条件与 sendInput 一致：已握手、键鼠总开关打开、持有操作权。
    // 未持操作权时先申请令牌并返回 false（不丢字：调用方保留输入让用户重试）；
    // 空串 / 超过 kMaxInputTextUnits / 未就绪同样返回 false。
    bool sendText(const QString &text);

    void requestToken();  // 幂等：已有在途请求不再发（防刷屏）
    void releaseToken();  // 主动释放（会通知对端）

    // ---- 状态查询（给 UI / 测试）----
    bool ready() const { return ready_; }               // 已握手
    bool connected() const { return session_ != nullptr; }  // 已建会话对象（可能仍在连 / 已连失败）
    // 协议 v9：文件通道是否已就绪（控制通道握手成功 + 收到票据 + 第二条连接
    // 鉴权完成）。sendFiles / sendClipboardFiles 需要它为 true。
    bool fileChannelReady() const { return fileReady_ && fileSession_ != nullptr; }
    bool hasToken() const { return hasToken_; }
    bool canRequestToken() const { return !tokenRequested_ && !tokenCooldownActive(); }
    bool reconnectPending() const;
    Session *session() const { return session_; }
    // 协议 v9 文件通道的会话（未建 / 已断开时为 nullptr）。主要给收尾（等缓冲排空）
    // 与测试用：文件数据都走它，控制连接的排空口径不等于文件发完了。
    Session *fileSession() const { return fileSession_; }

    // 死链判定（纯函数，便于不起真连接就钉住口径）。判据 = 对端静默超过了
    // deadTimeoutMs；静默的**计时起点**分两种：
    // · hasReceived：从「最后一次收到字节」起算（msSinceLastRx）；
    // · 一次都没收过（TCP 刚连上、握手还没回来）：从「本次尝试已过去多久」起算。
    // 后者不能用 msSinceLastRx —— 那时它还是「从未收到」哨兵，会让刚连上的
    // 连接在首个心跳 tick 就被判死。
    static bool isDeadLink(bool hasReceived, qint64 msSinceLastRx,
                           qint64 attemptElapsedMs, qint64 deadTimeoutMs);

    // 这条 socket 的错误是否属于「当前这条连接」（纯函数，同 isDeadLink 的理由）。
    // teardown() 之后旧 socket 不会立刻消失（Session 走 deleteLater），它迟到的
    // 错误若被结算，会把**新一轮**尝试误判成失败 —— 等真握手回来时又被「已结算」
    // 挡在门外，画面永远不来。
    static bool isCurrentSocket(const Session *session, const QAbstractSocket *socket);

    // ---- 外部注入的开关（不是连接的属性）----
    void setInputEnabled(bool on) { inputEnabled_ = on; }
    bool inputEnabled() const { return inputEnabled_; }

    // 上层（窗口）下发的「显示预算」= **这一格**的画面尺寸（**设备/物理像素**，
    // 不是逻辑像素 —— 见 MainWindow::pushDisplayBudget 的说明），作为解码输出的**尺寸上限框**。
    // 解码器会把 NV12 直接等比缩到这个框内（永不放大），省掉写全尺寸 ARGB32 的内存带宽。
    //
    // ⚠️ 立项时这里写的是「取窗口中央区，好让切换布局不用重新解码」——
    // **该理由已被实测推翻**（收益只取决于「输出面积 / 源面积」，中央区 ≈ 源的 79%
    // 等于 no-op）。改成**逐格**取，代价是换布局 / 占满之后要等一帧
    // 新尺寸的画面（由 MainWindow::scheduleDisplayBudget 排队重发）。
    //
    // ⚠️ 预算的**面积比要 ≲1/4** 才真的省（`nv12ToArgb32Scaled` 的收益守卫，2026-11-01
    // 由 1/9 放宽到 1/4）。面积比 > 1/4 时它会退回全尺寸，那点缩小改由 QPainter 做
    // （UI 线程 3.61 ms/帧）。4K 屏上做 2×2 格子时单格面积比正好 ≈ 1/4，落在能缩的一侧。
    //
    // 传 `QSize()`（无效）即关闭缩放。设早了也没关系：解码器是惰性创建的，
    // 这里只记下值，创建/重建时再下发。
    void setDisplayBudget(const QSize &size);
    QSize displayBudget() const { return displayBudget_; }
    // 解码线程重建的最小间隔（毫秒，默认 500）。
    //
    // 码流里的分辨率字段来自**对端数据**，可以被逐帧翻转；而重建解码线程是同步的
    // 重操作（停旧线程 + 起新线程 + 等 MFT 就绪，都在 UI 线程跑）。没有下限就等于
    // 把「逐帧重建」这条廉价 DoS 交到对端手里。测试里把它设成 0 或一个大值来观察
    // 「该重建时是否重建」与「抖动时是否被节流」。
    void setDecoderRebuildIntervalMs(int ms) { decoderRebuildIntervalMs_ = ms; }
    int  decoderRebuildIntervalMs() const { return decoderRebuildIntervalMs_; }
    // 注入「断线自动重连」偏好。**不**在此停下已有的退避定时器 ——
    // 关开关时上层应显式再调 `cancelReconnect()`（与旧 onAutoReconnectToggled 等价）。
    void setAutoReconnectEnabled(bool on) { autoReconnect_ = on; }
    bool autoReconnectEnabled() const { return autoReconnect_; }

    // 最近一次收到的音频格式（**缓存**，不是开关状态）。
    // 上层在「切格 / 打开音频开关」时用它把播放端按对的采样率起来 ——
    // 否则一旦错过开局那一帧配置，就得等到对端换默认设备才会有下一帧。
    bool        hasAudioFormat() const { return hasAudioFormat_; }
    AudioFormat audioFormat() const { return audioFormat_; }

    // ---- 多屏（协议 v5）----
    // 被控端广播来的**权威状态**（屏列表 + 当前在看哪块）。本端只缓存，不改它 ——
    // 「现在推的是哪块」由被控端说了算，见 protocol/ScreenControl.h 的分工说明。
    // 每次重连都会清空（列表属于「那台机器」，不是这条连接的偏好）。
    bool              hasScreenList() const { return hasScreenList_; }
    const ScreenList &screenList() const { return screenList_; }

    // 请求切到第 index 块屏。**只是请求** —— 真正生效与否看对端回的新 SCREEN_LIST。
    // 未握手 / 序号越界返回 false（本地就拒掉，不浪费一次往返）。
    bool selectScreen(int index);
    // 停掉在途退避并清零计数（关自动重连 / 用户断开时用）。
    void cancelReconnect();

    // 文件通道自动重连的基准延迟（默认 1000 ms；1→2→4→8→10 s 封顶）。
    // 测试可压到毫秒级，不必真等 10 秒。
    void setFileReconnectBaseDelayMs(int ms) { fileReconnectBaseDelayMs_ = ms; }
    int  fileReconnectBaseDelayMs() const { return fileReconnectBaseDelayMs_; }

    // 自动重连退避的**基准延迟**（默认 1000 ms；随后 ×2、×4… 由封顶值截住）。
    // 做成可配置是为了让测试把它压到毫秒级，不必真等 30 秒。
    void setReconnectBaseDelayMs(int ms) { reconnectBaseDelayMs_ = ms; }
    int  reconnectBaseDelayMs() const { return reconnectBaseDelayMs_; }

    // 连续自动重连上限（默认 20 次；0 = 不限制）。到顶后停止自动重连并提示
    // 用户点【重连】（connectTo 会把计数清零重新计）。
    void setMaxReconnectAttempts(int max) { maxReconnectAttempts_ = max; }
    int  maxReconnectAttempts() const { return maxReconnectAttempts_; }

    // 令牌申请被拒后的冷却时长（默认 300 ms；0 = 不冷却）。冷却期间未持令牌的
    // 输入事件不再重发 TokenReq —— 否则一次按键就能刷出「申请→拒→再申请」风暴。
    void setTokenRetryCooldownMs(int ms) { tokenRetryCooldownMs_ = ms; }
    int  tokenRetryCooldownMs() const { return tokenRetryCooldownMs_; }

    // ---- 连接参数与收帧统计（给状态栏显示）----
    QString host() const { return lastHost_; }
    quint16 port() const { return lastPort_; }
    quint64 framesReceived() const { return rxFrames_; }
    quint64 bytesReceived() const { return rxBytes_; }

    // ---- 质量读数（状态栏悬停时显示的那几个数）----
    // 解码耗时（毫秒/帧，含色彩转换）。裸帧路径没有解码器、或还没解出过任何一帧
    // 时返回 -1 —— 「没有这个读数」与「耗时 0」是两件事，混在一起会给出相反的结论。
    double decodeMs() const;
    // 网络往返（毫秒）。问的是内核（TCP_INFO），未建会话 / 取不到时返回 -1。
    int rttMs() const;

signals:
    void logMessage(const QString &line);       // 所有日志（含诊断）；上层决定落盘/显示
    void statusMessage(const QString &text);    // 状态栏文案
    void handshakeFinished(bool ok, const QString &message);  // 握手成功 / 被拒 / 未握手即断
    void readyChanged(bool ready);
    void tokenChanged(bool hasToken);
    void tokenRequestRejected();                // 申请在途时被拒（对方锁定 / 他人持有）
    void stateChanged();                        // 需要重刷按钮可用性
    // sourceSize = **码流真实尺寸**（不是 image.size()）。
    // image 可能是等比缩小后的（见 setDisplayBudget），状态栏分辨率
    // 与上层统计口径必须用 sourceSize，否则会显示成缩小后的小尺寸。
    void frameReady(const QImage &image, qint64 bytes, const QSize &sourceSize);
    void clipboardReceived(const lanrdp::Frame &frame);  // 交给上层的剪贴板同步器

    // 音频（协议 v4）：配置帧先于数据帧到达。非法载荷在 `handleFrame` 里静默丢弃，
    // 不会发信号 —— 音频坏一块不值得把整条连接断掉。
    void audioConfigReceived(const lanrdp::AudioFormat &format);
    void audioDataReceived(qint64 tsMs, const QByteArray &pcm);
    // 屏列表变了（含着「当前在看哪块」的变化）。界面按它决定条上那项显不显示、
    // 勾在哪一条 —— 不做本地推测，一律以这一份为准。
    void screenListChanged(const lanrdp::ScreenList &list);
    // 已发出的选屏请求没被采纳（回来的屏列表 current 不是请求的那块）。
    // 服务端拒绝（未持操作权 / 那块屏已不可用）只回新列表不带原因，
    // 由「请求 → 对账」在本地补一条可见提示。
    void screenSelectRejected();
    void connectionLost();                      // 连接断开 → 上层复位界面
    void inputSent(int kind);                   // 成功发出一帧输入
    // 文件通道就绪 / 断开（协议 v9）。文件通道断开**不**触发 connectionLost，
    // 控制画面与输入不受影响；上层如需提示进度可观察这个信号。
    void fileChannelChanged(bool ready);

    // ---- 远端光标（协议 v8）----
    // 位置 / 尺寸都归一化到被抓显示器（0..65535，与输入坐标同口径）。
    // 形状是 ARGB32 预乘像素（见 protocol/Cursor.h），上层交 ScreenRenderer 叠加绘制。
    void cursorPosChanged(bool visible, quint16 nx, quint16 ny);
    void cursorShapeChanged(const lanrdp::CursorShape &shape);
    void cursorReset();                         // 连接拆除：收起这一格的光标叠层
    // 协议 v11：对方开启了 / 解除了隐私遮挡（SCREEN_CURTAIN）。上层据此在渲染器上
    // 画 / 撤黑遮罩 + 「对方已开启隐私遮挡」；连接拆除时若仍遮挡会补发一次 false。
    void curtainChanged(bool on);

    // 文件发送进度（封装 FileSender，不把 FileSender 暴露给 app）
    void fileStarted(const QString &fileName, quint64 totalSize);
    void fileProgress(quint64 sent, quint64 total);
    void fileFinished(bool ok, const QString &path, const QString &message);

    // 文件**接收**（被控端往本端发）。⚠️ 与上面三条**不能合用**：同一个窗口
    // 既能发也能收，合用一套信号会把两条进度打进同一条进度条。
    // 上层用它做两件事：状态栏提示，以及把成功的路径交给剪贴板同步器凑批。
    void fileReceiveStarted(const QString &fileName, quint64 totalSize);
    void fileReceiveProgress(quint64 received, quint64 total);
    void fileReceived(bool ok, const QString &path, const QString &message);

private slots:
    void onHeartbeatTick();
    void onReconnectTimeout();

private:
    void handleFrame(const Frame &frame);  // 收帧总入口（心跳 / 令牌 / 剪贴板 / 画面）
    // ---- 文件通道（协议 v9，第二条 TCP）----
    void handleFileFrame(const Frame &frame);   // 文件通道收帧总入口
    void maybeOpenFileChannel();                // 票据到 + 控制就绪时建第二条连接
    void dropFileChannel();                     // 拆文件通道（中止传输 / 丢弃半截文件）
    void scheduleFileReconnect();               // 文件通道断开的退避重连
    void onFileReconnectTimeout();
    void onFileAuthTimeout();
    void bindFileQueue();                  // 把发送队列绑到当前会话（文件通道）
    void ensureFileReceiver();             // 惰性建接收器（落盘目录固定取自 receiveDir_）
    void scheduleReconnect();
    void onSocketDisconnected();
    bool tokenCooldownActive() const
    {
        return tokenRetryCooldown_.isValid() && tokenRetryCooldownMs_ > 0
               && tokenRetryCooldown_.elapsed() < tokenRetryCooldownMs_;
    }

    Session      *session_    = nullptr;
    AuthClient   *authClient_ = nullptr;
    // 协议 v9：文件通道（第二条 TCP）独立于控制会话。文件帧与剪贴板文件清单只走它。
    Session      *fileSession_     = nullptr;
    AuthClient   *fileAuthClient_  = nullptr;
    QByteArray    fileTicket_;          // 控制通道下发的 32 B 文件通道票据
    bool          fileReady_       = false;
    bool          fileChannelEverReady_ = false;   // 是否 emit 过 true（避免重复 false）
    // 解码跑在**专属工作线程**里（DecoderWorker 持有 H264Decoder）。
    // 之前是 `H264Decoder *decoder_` 直接用 —— 4 路 4K 时把 UI 线程打到 125–155%，
    // 多视窗根本落不了地。惰性创建：首次收到 H.264 时按码流尺寸起一个 worker。
    DecoderWorker *decoder_   = nullptr;
    // 发送侧的「排队 + 整批放弃」全在这个类里（两个方向共用一份实现）。
    FileSendQueue *fileQueue_ = nullptr;
    // 接收侧：被控端也能往本端发文件（剪贴板文件反向）。同一个类被两端复用，
    // 所以同名、覆盖加后缀、上限这些规则天然一致。
    FileReceiver  *fileReceiver_ = nullptr;
    QString        receiveDir_;

    QTimer *heartbeatTimer_ = nullptr;  // 3 s：发心跳 + 判死
    QTimer *reconnectTimer_ = nullptr;  // singleShot：退避重连
    QTimer *fileReconnectTimer_ = nullptr;  // singleShot：文件通道断开的退避重连
    QTimer *fileAuthTimeout_    = nullptr;  // singleShot：文件通道握手超时

    bool hasToken_               = false;
    bool tokenRequested_         = false;
    int  tokenRetryCooldownMs_   = 300;
    QElapsedTimer tokenRetryCooldown_;   // 被拒后冷却计时（见 tokenCooldownActive）
    bool ready_                  = false;
    bool handshakeReported_      = false;  // 本次尝试是否已结算（旧 socket 迟到的错误不再冒泡）
    // 解码器打开失败的**连续次数**。不设一次性闩锁 —— 瞬态失败（如系统临时无
    // 解码器资源）会让画面永久黑屏。改为：只在**关键帧**上重试，连续失败到
    // kMaxDecoderOpenFailures 才彻底放弃（此后不再试，避免每帧都重建注定失败的 MFT）。
    int  decoderOpenFailures_    = 0;
    bool decoderUnavailable_     = false;  // 已判定「解码器在本机不可用」，不再重试
    // 上次**成功重建**解码线程的时刻（ms）。与 decoderRebuildIntervalMs_ 一起把
    // 「尺寸抖动 ⇒ 逐帧重建」挡住。
    int    decoderRebuildIntervalMs_ = 500;
    qint64 lastDecoderRebuildMs_     = 0;
    bool userInitiatedDisconnect_ = false;  // 用户主动断开 -> 抑制重连
    // 对端**明确拒绝了口令**。与「网络故障」必须分开：网断了该重连，口令错了
    // 重连一万次还是错 —— 只会每 30 s 刷一遍自己的日志，同时把被控端那侧的
    // 失败退避桶永远压在「刚失败过」的状态上。只在对方回了拒绝时才置位，
    // 由 connectTo() 在每次新的连接尝试时清掉（用户改了口令点【重连】也走这条路）。
    bool authRejected_            = false;
    bool inputEnabled_           = false;   // 全局键鼠开关（由上层注入）
    bool autoReconnect_          = true;
    bool hasAudioFormat_         = false;   // 是否已收到过音频配置帧
    bool peerCurtained_          = false;   // v11：对端当前是否处于隐私遮挡
    AudioFormat audioFormat_;               // 最近一次的音频格式（见 hasAudioFormat）
    bool        hasScreenList_   = false;   // 是否已收到过屏列表（重连即清空）
    ScreenList  screenList_;                // 最近一次的屏列表 + 当前那块
    int         pendingScreenSelect_ = -1;  // 已发出、等下一份屏列表对账的选屏请求（-1 = 无）
    QSize displayBudget_;                   // 解码输出尺寸上限框（由窗口下发）

    QString lastHost_;
    quint16 lastPort_ = 0;
    QString lastPassword_;
    int     reconnectAttempt_ = 0;
    int     reconnectBaseDelayMs_ = 1000;  // 退避基准（1 → 2 → 4 … s，测试可压到毫秒）
    int     maxReconnectAttempts_ = 20;    // 连续自动重连上限（0 = 不限）
    int     fileReconnectAttempt_ = 0;     // 文件通道连续重连次数（就绪即清零）
    int     fileReconnectBaseDelayMs_ = 1000;  // 文件通道退避基准（1→2→4→8→10 s 封顶）
    QElapsedTimer attemptTimer_;  // 本次连接尝试已过去多久（判「连上却没握手」用）

    quint64 rxFrames_ = 0;
    quint64 rxBytes_  = 0;

    // 解码异步了，`frameDecoded` 回调里拿不到触发它的那个 frame。
    // 把「最近一次投递的 H.264 帧载荷字节数」记在这里供回调统计用
    // （口径 = 每产出一张图就加一次该帧 payload 字节）。
    qint64 pendingFrameBytes_ = 0;
};

} // namespace lanrdp
