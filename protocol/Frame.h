#pragma once

#include <QByteArray>
#include <QMetaType>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace lanrdp {

// 帧 Magic 'LR'。作为 2 字节标签，按“先 'L' 后 'R'”写在线上，
// 因此 0x4C52 以 big-endian 形式落到字节流：0x4C('L'), 0x52('R')。
constexpr std::uint16_t kMagic    = 0x4C52;
// 协议版本。
// **v2 = 挑战-响应握手**（服务端先发 Challenge，客户端回 HMAC 响应）。
// **v3 = CLIPBOARD_TEXT 去掉 4 字节 `seq` 头部**（载荷就是裸 UTF-8 文本）。
// **v4 = 引入音频两帧**（AUDIO_CONFIG 17 / AUDIO_DATA 18，单向系统声音）。
// **v5 = 多屏两帧**（SCREEN_LIST 19 / SCREEN_SELECT 20）。
// **v6 = 剪贴板文件清单帧**（CLIPBOARD_FILES 21：一次复制里的文件名与个数）。
// **v7 = 文本直送帧**（INPUT_TEXT 22：UTF-16 码元序列，被控端以 Unicode 注入，
//        不依赖对方输入法；见 protocol/InputEvent.h 的 encodeInputText）
//        与取消传输帧（FILE_CANCEL 23：发送端中止在途文件，接收端立刻清理半截文件）。
// **v8 = 远端光标两帧**（CURSOR_POS 24 / CURSOR_SHAPE 25：被控端把鼠标指针的
//        可见性 + 位置 + 形状发给控制端叠加绘制；见 protocol/Cursor.h）。
// **v9 = 文件通道拆分**（FILE_CHANNEL_TICKET 26：控制通道鉴权成功后下发 32 B 票据；
//        控制端另起第二条 TCP，在 HANDSHAKE_REQ 载荷里声明文件角色 + 票据；
//        CLIPBOARD_FILES 与 FILE_* 全部改走文件通道；见 protocol/FileChannel.h）。
// **v10 = 口令 KDF**（挑战-响应改用 PBKDF2-HMAC-SHA256 派生密钥后再 HMAC nonce，
//        帧格式不变；只为了让新旧端硬判不混跑，必须升版本；见 net/Auth.h）。
// **v11 = 文件回执 + 遮挡黑屏**（FILE_RESULT 27：文件通道上接收端对一次传输的终态
//        回执，发送端据此判成功 / 带对端原因失败；SCREEN_CURTAIN 28：被控端遮挡
//        状态帧，控制端画黑遮罩与提示；见 protocol/FileTransfer.h / ScreenCurtain.h）。
// v1 的「客户端先发 sha256 摘要」流程已废弃且被拒（tryParse 对不上版本直接 Invalid）。
// 单二进制双角色、两端同时更新 ⇒ 无兼容负担（同心跳帧：本就要求同版本）。
constexpr std::uint8_t  kVersion  = 11;

// 帧头固定 8 字节：
// Magic[2]='LR' | Version[1] | Type[1] | PayloadLen[4, little-endian]
constexpr std::size_t kHeaderSize = 8;

// PayloadLen 的硬上限。
//
// 为什么必须有：帧头在鉴权**之前**就被解析，PayloadLen 又是 32 位，
// 未认证的对端只要发送一个声明 0xFFFFFFFF 的头再缓慢滴流，接收缓冲就会
// 无上限增长直到进程 OOM；而 tryParse 对荒唐长度只会返回 Incomplete
// （永远等下去），状态不会自愈。
//
// 取值依据：需容纳最大 4K H.264 关键帧（实测远小于 4 MiB），32 MiB 留足余量。
// 注意：这不是「业务帧」的上限，而是「流已损坏」的判定门槛。
//
// ⚠️ 裸帧（未走 H.264 的回退路径）离这条线很近：4K BGRA = 3840×2160×4 + 8
// 已达 33,177,608 字节，只差 1.1%；5K/8K 必然超限。超限的帧**发不出去**
// （`serialize()` 拒发、`Session::sendFrame` 丢帧并警告），不会悄悄截断成
// 半帧 —— 截断只会让对端判流损坏然后断连，那种失败现场无从诊断。
constexpr std::uint32_t kMaxPayloadLen = 32u * 1024u * 1024u;

// 鉴权**前**的帧载荷上限。
//
// 握手阶段合法帧只有 0 / 32 / 64 字节（HANDSHAKE_REQ 空、CHALLENGE 32 B nonce、
// RESPONSE 32 B 摘要），64 KiB 留足余量；而总上限 32 MiB × 8 条未认证连接 =
// 256 MiB 常驻，是未认证对端零成本就能触发的内存占用。HostServer 在 Session
// 建起时压到这个值，鉴权通过后放开回 kMaxPayloadLen。
constexpr std::uint32_t kMaxPreAuthPayloadLen = 64u * 1024u;

// 帧类型（值一经确定不再改变）
//
// 注意必须用 enum class：非作用域枚举会把 InputEvent / FileHeader 等枚举量
// 注入 lanrdp 命名空间，与同名的消息结构体（如 InputEvent）撞名。
enum class FrameType : std::uint8_t
{
    HandshakeReq    = 1,
    HandshakeOk     = 2,
    HandshakeDeny   = 3,
    ScreenFrameRaw  = 4,
    InputEvent      = 5,
    ScreenFrameH264 = 6,
    FileHeader      = 7,
    FileChunk       = 8,
    FileEnd         = 9,
    TokenReq        = 10,
    TokenGrant      = 11,
    TokenRelease    = 12,
    ClipboardText   = 13,
    Heartbeat       = 14, // 单向保活：各自定时器发送，收到**不回帧**（回复会乒乓成风暴）
    // 挑战-响应握手：服务端先发 Challenge（32 B nonce），客户端回 Response
    // （HMAC-SHA256(口令, nonce)）。HandshakeReq 保留为「客户端声明 + 发起」帧，
    // 载荷为空 —— 摘要不再上线，被动嗅探者拿不到可重放的东西。
    HandshakeChallenge = 15,
    HandshakeResponse  = 16,
    // 音频（v4）：配置帧先于数据帧到达（TCP 有序）。
    AudioConfig        = 17, // 载体格式（采样率 / 声道 / 位深 / 块长）
    AudioData          = 18, // 时间戳 + S16LE 交织 PCM
    // 多屏（v5）：LIST 是状态、SELECT 是请求，语义见 protocol/ScreenControl.h。
    ScreenList         = 19, // 屏列表 + 当前在用哪块（被控端 → 控制端，唯一权威）
    ScreenSelect       = 20, // 请求切到第几块（控制端 → 被控端）
    // 剪贴板文件（v6）：一次「复制文件」的清单，先于这批 FILE_* 到达。
    // 接收侧靠它知道「这几个文件属于同一批，凑齐后写进剪贴板」。
    ClipboardFiles     = 21,
    // 文本直送（v7）：一段 UTF-16 码元序列，被控端用 KEYEVENTF_UNICODE 注入。
    // 解决「对方输入法起不了字」：绕开 VK 映射与 IME，直接送字符。
    InputText          = 22,
    // 取消传输（v7）：发送端中止在途文件，载荷只有 transferId（4 B）。
    // 接收端据此立刻删掉半截文件，不必干等无块超时。
    FileCancel         = 23,
    // 远端光标（v8）：位置/可见性 + 形状（ARGB32 预乘像素）。被控端 → 已鉴权控制端。
    // 桌面复制位图不含指针，指针走独立旁路（见 protocol/Cursor.h）。
    CursorPos          = 24,
    CursorShape        = 25,
    // 文件通道票据（v9）：被控端在控制通道鉴权成功后下发一张 32 B 随机票据，
    // 控制端另开第二条 TCP（文件通道）时在 HANDSHAKE_REQ 载荷里带上它完成绑定。
    // 只在控制通道出现一次；文件通道只允许 CLIPBOARD_FILES / FILE_* 与握手帧。
    FileChannelTicket  = 26,
    // 文件回执（v11）：文件通道上接收端对一次传输的终态回执（成功 / 失败 + 原因）。
    // 只允许走文件通道；控制通道收到忽略。见 protocol/FileTransfer.h。
    FileResult         = 27,
    // 隐私遮挡状态（v11）：被控端在控制通道广播 [on/off]；控制端据此画黑遮罩 +
    // 「对方已开启隐私遮挡」。遮挡期间新连入在鉴权后补发当前状态。
    ScreenCurtain      = 28,
};

// 从字节流前端解析一帧的结果
enum class ParseStatus
{
    Ok,         // 解析成功，消费掉一整帧
    Incomplete, // 数据不足，需等待更多字节
    Invalid,    // Magic / Version 非法（流已损坏）
};

struct Frame
{
    std::uint8_t type    = 0;
    std::uint8_t version = kVersion;
    QByteArray   payload;

    // 序列化为字节流（头 + payload）。
    QByteArray serialize() const;

    // 便捷解析：仅当 data 前端恰有一整帧且合法时返回该帧，否则 nullopt。
    static std::optional<Frame> parse(const QByteArray &data);

    // 增量解析（供 Session 流式分帧使用）：
    // Ok -> *out 填充该帧，*consumed = 该帧总字节数
    // Incomplete -> 目标不变（等待更多字节）
    // Invalid -> 目标不变（调用方应断开）
    //
    // `offset` 允许从 data 的中间开始解析（默认 0）。
    // Session 靠它在缓冲里推进下标而不拷贝前缀 —— 否则每帧都要 mid() 一份，
    // 小帧洪峰下退化为 O(n²)。*consumed 仍报「该帧自身总字节数」，不含 offset。
    // `maxPayloadLen` 是本次解析允许的单帧载荷上限（默认协议总上限
    // kMaxPayloadLen）。握手期间 Session 会传 kMaxPreAuthPayloadLen：超过即
    // Invalid（等同流损坏，调用方断开），不让未认证连接声明一个 32 MiB 的帧。
    static ParseStatus tryParse(const QByteArray &data, Frame *out, qsizetype *consumed,
                                qsizetype offset = 0,
                                std::uint32_t maxPayloadLen = kMaxPayloadLen);
};

} // namespace lanrdp

Q_DECLARE_METATYPE(lanrdp::Frame)
