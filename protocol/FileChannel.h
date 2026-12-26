#pragma once

#include <QByteArray>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace lanrdp {

// 文件通道票据长度（字节）。与 auth::kNonceSize 同量级（都是 32 字节随机值）。
constexpr std::size_t kFileChannelTicketSize = 32;

// HANDSHAKE_REQ 的载荷格式（协议 v9）：
//   · 空载荷            = 控制通道（与 v8 完全一致）；
//   · 33 B = [0x01][32 B ticket] = 文件通道（角色字节 + 票据）；
//   · 其他任何非空载荷  = 非法（服务端按 Binding 拒绝）。
//
// 为什么要把角色/票据放进 HANDSHAKE_REQ：握手的「挑战-响应」本身只能证明
// 「知道口令」，分不出连进来的是控制端还是文件端；而文件端必须绑定到某条
// 已鉴权的控制会话上（一控多时每条控制会话各有一条文件通道）。
struct HandshakeHello
{
    enum class Role
    {
        Control,
        File,
    };

    Role       role = Role::Control;
    QByteArray ticket;   // 仅 File 角色有值，固定 kFileChannelTicketSize 字节
};

// 解析 HANDSHAKE_REQ 载荷。空 -> Control；恰好 33 B 且首字节 0x01 -> File；
// 其余（长度不对、角色字节不对、随机字节）一律返回 nullopt。
std::optional<HandshakeHello> decodeHandshakeHello(const QByteArray &payload);

// 生成文件通道 HANDSHAKE_REQ 载荷（[0x01][ticket]）。
// 票据长度不是 kFileChannelTicketSize 时返回空 QByteArray（调用方应拒发）。
QByteArray encodeFileChannelHello(const QByteArray &ticket);

// 是否是「必须走文件通道」的帧类型：CLIPBOARD_FILES 与 FILE_HEADER/CHUNK/END/CANCEL/RESULT。
// 控制通道收到这些帧一律忽略；文件通道收到其余帧一律忽略（角色隔离）。
bool isFileRelatedFrame(std::uint8_t type);

} // namespace lanrdp
