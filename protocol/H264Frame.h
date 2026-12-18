#pragma once

#include <QByteArray>

#include <cstdint>
#include <optional>

namespace lanrdp {

// SCREEN_FRAME_H264（type=6）载荷布局，全部小端：
// [width u32][height u32][flags u8][Annex-B 码流...]
// flags 的 bit0 表示关键帧——该帧自带 SPS/PPS/IDR，解码器可由此帧起独立解码。
//
// 码流长度不单独存：外层 Frame 的 PayloadLen 已经精确定界，
// 本层只需防御头部本身非法的情况。
constexpr int kH264FrameHeaderSize = 9;

// 单帧允许的最大边长；超出即视为伪造载荷，避免被骗出巨额分配。
constexpr quint32 kH264MaxDimension = 8192;

// 单帧允许的最大像素数（覆盖到 8K 横屏 8192×4320）。
//
// 只看逐边上限挡不住 8192×8192（约 67M 像素）这类方形声明：一个极小的码流
// 就能让解码端按它分配上百 MiB 的输出缓冲，多路并发即数百 MiB。像素预算把
// 上限钉在 8K 档（约 35.4M 像素）。
constexpr quint64 kH264MaxPixels = 8192ull * 4320ull;

// 宽高是否合法：正数、逐边不超 kH264MaxDimension、总像素不超 kH264MaxPixels。
// 编解码两侧与解码器（含 MFT 回报的真实输出尺寸）共用，避免各写一份早晚漂移。
bool isValidH264Size(quint32 width, quint32 height);

struct H264Frame
{
    quint32    width     = 0;
    quint32    height    = 0;
    bool       keyframe  = false;
    QByteArray bitstream;   // Annex-B：以 00 00 00 01 起始码分隔的 NALU
};

// 编码为 SCREEN_FRAME_H264 载荷；尺寸为 0、超上限或码流为空时返回空数组。
QByteArray encodeH264Frame(const H264Frame &frame);

// 载荷非法（过短、尺寸为 0 或超上限、没有码流）时返回 nullopt。
std::optional<H264Frame> decodeH264Frame(const QByteArray &payload);

} // namespace lanrdp
