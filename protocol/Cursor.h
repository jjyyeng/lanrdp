#pragma once

#include <QByteArray>
#include <QImage>
#include <QMetaType>

#include <optional>

namespace lanrdp {

// 远端光标两帧（协议 v8，帧类型 24 / 25）。
//
// 要解决的问题：被控端桌面复制给出的位图**不含鼠标指针**（指针走 DXGI 独立旁路），
// 控制端此前只看得到自己的十字光标，看不到对方真实的箭头 / 文本插入符 / 手形 / 缩放
// 光标。这里把指针位置与形状作为独立帧下发，控制端叠在画面上画出来。
//
// 分工：
// · CURSOR_POS   = 状态：可见性 + 光标**形状左上角**的归一化位置。像素动了就发。
//   （DXGI_OUTDUPL_POINTER_POSITION 的 Position 是形状左上角、不是热点；
//   官方文档明说热点不参与绘制位置 —— 别按常识再减一次 hotspot。）
// · CURSOR_SHAPE = 状态：形状变了才发一次；新接入的控制端由被控端补发当前形状。
//
// 坐标口径：归一化到**被抓显示器**的 0..65535，但按「像素 / 尺寸」比例映射
// （不是输入坐标那种端点式 size-1）—— 位置与尺寸同一条公式，控制端按
// `targetRect.left + nx / 65535 * targetRect.width` 还原即可，不受解码缩放影响。
//
// 形状像素统一为 ARGB32 预乘（小端时内存顺序 B,G,R,A，与 QImage::Format_ARGB32_Premultiplied
// 的紧密行布局一致）。单色 / 掩码色光标的解码（含反色像素的近似）在被控端完成。

// 光标形状单边像素上限。系统光标常见 32–64 px；256 留足自定义大光标的余量，
// 同时把单帧载荷顶在 256×256×4 ≈ 256 KiB 以内。
constexpr quint16 kCursorMaxDimension = 256;

constexpr qsizetype kCursorPosPayloadSize = 5;      // flags:u8 | nx:u16 | ny:u16
constexpr qsizetype kCursorShapeHeaderSize = 8;    // w:u16 | h:u16 | normW:u16 | normH:u16

struct CursorPos
{
    bool    visible = false;
    quint16 nx      = 0;   // 光标形状左上角，归一化到被抓显示器（0..65535）
    quint16 ny      = 0;
};

struct CursorShape
{
    quint16    width  = 0;   // 形状像素尺寸（数据布局用）
    quint16    height = 0;
    quint16    normW  = 0;   // 归一化到被抓显示器的显示尺寸（1..65535）
    quint16    normH  = 0;
    QByteArray pixels;       // width*height*4，ARGB32 预乘（B,G,R,A）
};

QByteArray encodeCursorPos(const CursorPos &pos);
std::optional<CursorPos> decodeCursorPos(const QByteArray &payload);

// 非法形状（尺寸越界 / 像素长度对不上 / 归一化尺寸为 0）返回空数组（拒发）。
QByteArray encodeCursorShape(const CursorShape &shape);
std::optional<CursorShape> decodeCursorShape(const QByteArray &payload);

// 把形状像素还原成 ARGB32 预乘 QImage；形状不合法返回空图。
QImage cursorShapeImage(const CursorShape &shape);

} // namespace lanrdp

Q_DECLARE_METATYPE(lanrdp::CursorShape)
