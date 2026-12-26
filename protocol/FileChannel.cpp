#include "protocol/FileChannel.h"

#include "protocol/Frame.h"

namespace lanrdp {

std::optional<HandshakeHello> decodeHandshakeHello(const QByteArray &payload)
{
    if (payload.isEmpty()) {
        HandshakeHello hello;
        hello.role = HandshakeHello::Role::Control;
        return hello;
    }

    // 角色字节 0x01 + 固定 32 B 票据，长度必须是 1 + 32 = 33。
    constexpr char kFileRoleByte = 0x01;
    if (payload.size() != static_cast<qsizetype>(1 + kFileChannelTicketSize)
        || payload.at(0) != kFileRoleByte) {
        return std::nullopt;
    }

    HandshakeHello hello;
    hello.role   = HandshakeHello::Role::File;
    hello.ticket = payload.mid(1, static_cast<qsizetype>(kFileChannelTicketSize));
    return hello;
}

QByteArray encodeFileChannelHello(const QByteArray &ticket)
{
    if (ticket.size() != static_cast<qsizetype>(kFileChannelTicketSize))
        return QByteArray();

    QByteArray out;
    out.reserve(1 + static_cast<qsizetype>(kFileChannelTicketSize));
    out.append(char(0x01));
    out.append(ticket);
    return out;
}

bool isFileRelatedFrame(std::uint8_t type)
{
    switch (static_cast<FrameType>(type)) {
    case FrameType::ClipboardFiles:
    case FrameType::FileHeader:
    case FrameType::FileChunk:
    case FrameType::FileEnd:
    case FrameType::FileCancel:
    case FrameType::FileResult:
        return true;
    default:
        return false;
    }
}

} // namespace lanrdp
