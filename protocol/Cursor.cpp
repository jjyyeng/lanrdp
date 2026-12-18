#include "protocol/Cursor.h"

#include "protocol/LE.h"

#include <cstring>

namespace lanrdp {

namespace {

bool isValidShape(const CursorShape &shape)
{
    if (shape.width == 0 || shape.width > kCursorMaxDimension)
        return false;
    if (shape.height == 0 || shape.height > kCursorMaxDimension)
        return false;
    if (shape.normW == 0 || shape.normH == 0)
        return false;
    const qsizetype expected = qsizetype(shape.width) * shape.height * 4;
    return shape.pixels.size() == expected;
}

} // namespace

QByteArray encodeCursorPos(const CursorPos &pos)
{
    QByteArray out;
    out.reserve(kCursorPosPayloadSize);
    le::appendU8(out, pos.visible ? 1 : 0);
    le::appendU16(out, pos.nx);
    le::appendU16(out, pos.ny);
    return out;
}

std::optional<CursorPos> decodeCursorPos(const QByteArray &payload)
{
    if (payload.size() != kCursorPosPayloadSize)
        return std::nullopt;
    const quint8 flags = le::readU8(payload, 0);
    if ((flags & 0xFEu) != 0)
        return std::nullopt;   // 保留位必须为 0

    CursorPos pos;
    pos.visible = (flags & 1u) != 0;
    pos.nx      = le::readU16(payload, 1);
    pos.ny      = le::readU16(payload, 3);
    return pos;
}

QByteArray encodeCursorShape(const CursorShape &shape)
{
    if (!isValidShape(shape))
        return QByteArray();

    QByteArray out;
    out.reserve(kCursorShapeHeaderSize + shape.pixels.size());
    le::appendU16(out, shape.width);
    le::appendU16(out, shape.height);
    le::appendU16(out, shape.normW);
    le::appendU16(out, shape.normH);
    out.append(shape.pixels);
    return out;
}

std::optional<CursorShape> decodeCursorShape(const QByteArray &payload)
{
    if (payload.size() < kCursorShapeHeaderSize)
        return std::nullopt;

    CursorShape shape;
    shape.width  = le::readU16(payload, 0);
    shape.height = le::readU16(payload, 2);
    shape.normW  = le::readU16(payload, 4);
    shape.normH  = le::readU16(payload, 6);

    if (shape.width == 0 || shape.width > kCursorMaxDimension)
        return std::nullopt;
    if (shape.height == 0 || shape.height > kCursorMaxDimension)
        return std::nullopt;
    if (shape.normW == 0 || shape.normH == 0)
        return std::nullopt;

    // 长度必须精确匹配：多一个字节或少一个字节都说明两端对布局认知不一致。
    // 先比长度再切片 —— 尺寸字段来自网络，不能拿它分配后再判断。
    const qsizetype expected = qsizetype(shape.width) * shape.height * 4;
    if (payload.size() != kCursorShapeHeaderSize + expected)
        return std::nullopt;

    shape.pixels = payload.mid(kCursorShapeHeaderSize, expected);
    return shape;
}

QImage cursorShapeImage(const CursorShape &shape)
{
    if (!isValidShape(shape))
        return QImage();

    QImage image(shape.width, shape.height, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull())
        return QImage();

    const int rowBytes = int(shape.width) * 4;
    const auto *src = reinterpret_cast<const uchar *>(shape.pixels.constData());
    for (int y = 0; y < int(shape.height); ++y)
        std::memcpy(image.scanLine(y), src + qsizetype(y) * rowBytes, size_t(rowBytes));
    return image;
}

} // namespace lanrdp
