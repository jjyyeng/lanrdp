#include "protocol/ScreenCurtain.h"

namespace lanrdp {

QByteArray encodeScreenCurtain(bool on)
{
    QByteArray out;
    out.reserve(static_cast<int>(kScreenCurtainSize));
    out.append(static_cast<char>(on ? 1 : 0));
    return out;
}

std::optional<bool> decodeScreenCurtain(const QByteArray &payload)
{
    if (static_cast<std::size_t>(payload.size()) != kScreenCurtainSize)
        return std::nullopt;
    const unsigned char v = static_cast<unsigned char>(payload.at(0));
    if (v != 0 && v != 1)
        return std::nullopt;
    return v == 1;
}

} // namespace lanrdp
