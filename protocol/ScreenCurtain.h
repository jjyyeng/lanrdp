#pragma once

#include <QByteArray>

#include <cstddef>
#include <optional>

namespace lanrdp {

// SCREEN_CURTAIN（帧类型 28，协议 v11）—— 被控端隐私遮挡的状态帧。
//
// 方向：被控端 → 控制通道上所有已鉴权会话（广播）。
// 载荷只有 1 字节：[on:u8]（0 = 解除遮挡，1 = 已开启遮挡）。
//
// 为什么需要它：
// · 遮挡期间被控端发一帧纯黑 IDR 后停流；控制端本地据此画黑遮罩 +
//   「对方已开启隐私遮挡」，让「黑屏」与「卡死 / 断流」可区分；
// · 遮挡期间新连入的会话在鉴权成功后被补发当前状态（它没收到过那帧黑 IDR）；
// · 解除遮挡时再广播一帧 off，控制端撤掉遮罩（随后恢复的首帧是 IDR）。
constexpr std::size_t kScreenCurtainSize = 1;

// 编码：固定 1 字节（on -> 1，off -> 0）。
QByteArray encodeScreenCurtain(bool on);

// 解码：必须恰好 1 字节且取值只能是 0 或 1，其余返回 nullopt。
std::optional<bool> decodeScreenCurtain(const QByteArray &payload);

} // namespace lanrdp
