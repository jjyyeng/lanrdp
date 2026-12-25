#include "viewer/KeyMap.h"

#include <QtCore/Qt>

namespace lanrdp {

std::uint16_t qtKeyToVirtualKey(int qtKey, Qt::KeyboardModifiers mods)
{
    // 「这是小键盘吗」必须先判 —— 小键盘的 - . / * 与主键盘同名同 key()，
    // 只有 Modifier 能区分，而它们对应的 VK 完全不同（VK_SUBTRACT vs VK_OEM_MINUS…）。
    const bool keypad = mods.testFlag(Qt::KeypadModifier);
    if (keypad) {
        if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9)
            return static_cast<std::uint16_t>(0x60 + (qtKey - Qt::Key_0));   // VK_NUMPAD0..9
        switch (qtKey) {
        case Qt::Key_Asterisk:
        case Qt::Key_multiply:  return 0x6A;   // VK_MULTIPLY
        case Qt::Key_Plus:      return 0x6B;   // VK_ADD
        case Qt::Key_Minus:     return 0x6D;   // VK_SUBTRACT
        case Qt::Key_Period:
        case Qt::Key_Comma:     return 0x6E;   // VK_DECIMAL（小数点键，随区域可能是逗号）
        case Qt::Key_Slash:     return 0x6F;   // VK_DIVIDE
        default:                break;
        }
    }

    // 先处理需要显式对应的控制键与符号键，
    // 再统一处理「Qt 码与 VK 码同值」的字母 / 数字 / 功能键区间，
    // 这样区间判断绝不会误伤符号键（例如 Qt::Key_Semicolon 与数字区间相邻）。
    switch (qtKey) {
    case Qt::Key_Escape:       return 0x1B;
    case Qt::Key_Tab:          return 0x09;
    case Qt::Key_Backtab:      return 0x09;
    case Qt::Key_Backspace:    return 0x08;
    case Qt::Key_Return:       return 0x0D;
    case Qt::Key_Enter:        return 0x0D;
    case Qt::Key_Insert:       return 0x2D;
    case Qt::Key_Delete:       return 0x2E;
    case Qt::Key_Pause:        return 0x13;
    case Qt::Key_Print:        return 0x2C;
    case Qt::Key_Home:         return 0x24;
    case Qt::Key_End:          return 0x23;
    case Qt::Key_Left:         return 0x25;
    case Qt::Key_Up:           return 0x26;
    case Qt::Key_Right:        return 0x27;
    case Qt::Key_Down:         return 0x28;
    case Qt::Key_PageUp:       return 0x21;
    case Qt::Key_PageDown:     return 0x22;
    case Qt::Key_Shift:        return 0x10;
    case Qt::Key_Control:      return 0x11;
    case Qt::Key_Alt:          return 0x12;
    case Qt::Key_Meta:         return 0x5B;  // VK_LWIN
    case Qt::Key_CapsLock:     return 0x14;
    case Qt::Key_NumLock:      return 0x90;
    case Qt::Key_ScrollLock:   return 0x91;
    case Qt::Key_Space:        return 0x20;
    case Qt::Key_Minus:        return 0xBD;
    case Qt::Key_Equal:        return 0xBB;
    case Qt::Key_BracketLeft:  return 0xDB;
    case Qt::Key_BracketRight: return 0xDD;
    case Qt::Key_Backslash:    return 0xDC;
    case Qt::Key_Semicolon:    return 0xBA;
    case Qt::Key_Apostrophe:   return 0xDE;
    case Qt::Key_QuoteLeft:    return 0xC0;
    case Qt::Key_Comma:        return 0xBC;
    case Qt::Key_Period:       return 0xBE;
    case Qt::Key_Slash:        return 0xBF;
    case Qt::Key_Help:         return 0x2F;  // VK_HELP
    case Qt::Key_Menu:         return 0x5D;  // VK_APPS（右键菜单键）

    // 媒体 / 音量 / 浏览器 / 启动键（VK 在 Win32 的 OEM 区，Qt 与 VK 不同值）
    case Qt::Key_MediaNext:    return 0xB0;  // VK_MEDIA_NEXT_TRACK
    case Qt::Key_MediaPrevious:return 0xB1;  // VK_MEDIA_PREV_TRACK
    case Qt::Key_MediaStop:    return 0xB2;  // VK_MEDIA_STOP
    case Qt::Key_MediaTogglePlayPause:
    case Qt::Key_MediaPlay:
    case Qt::Key_MediaPause:   return 0xB3;  // VK_MEDIA_PLAY_PAUSE（系统只有一个播放/暂停键）
    case Qt::Key_VolumeMute:   return 0xAD;  // VK_VOLUME_MUTE
    case Qt::Key_VolumeDown:   return 0xAE;  // VK_VOLUME_DOWN
    case Qt::Key_VolumeUp:     return 0xAF;  // VK_VOLUME_UP
    case Qt::Key_LaunchMail:   return 0xB4;  // VK_LAUNCH_MAIL
    case Qt::Key_LaunchMedia:  return 0xB5;  // VK_LAUNCH_MEDIA_SELECT
    case Qt::Key_Back:         return 0xA6;  // VK_BROWSER_BACK
    case Qt::Key_Forward:      return 0xA7;  // VK_BROWSER_FORWARD
    case Qt::Key_Refresh:      return 0xA8;  // VK_BROWSER_REFRESH
    case Qt::Key_Stop:         return 0xA9;  // VK_BROWSER_STOP
    case Qt::Key_Search:       return 0xAA;  // VK_BROWSER_SEARCH
    case Qt::Key_Favorites:    return 0xAB;  // VK_BROWSER_FAVORITES
    default:                   break;
    }

    if (qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z)
        return static_cast<std::uint16_t>(qtKey);  // 0x41..0x5A

    if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9)
        return static_cast<std::uint16_t>(qtKey);  // 0x30..0x39

    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F12)
        return static_cast<std::uint16_t>(0x70 + (qtKey - Qt::Key_F1));  // VK_F1..VK_F12

    if (qtKey >= Qt::Key_F13 && qtKey <= Qt::Key_F24)
        return static_cast<std::uint16_t>(0x7C + (qtKey - Qt::Key_F13));  // VK_F13..VK_F24

    // 还剩 IME 组字 / 未列出的特殊键：返回 0，由上层本地丢弃。
    // 中文等需要组字的输入走「文本直送」（INPUT_TEXT 帧，见 protocol/InputEvent.h）。
    return 0;
}

bool qtKeyIsExtended(int qtKey, Qt::KeyboardModifiers mods)
{
    // 小键盘除号是 VK_DIVIDE —— 按扩展键规范必须置位，否则被控端收到的是
    // 主键盘斜杠（VK_OEM_2），行为完全不同。
    if (mods.testFlag(Qt::KeypadModifier) && qtKey == Qt::Key_Slash)
        return true;

    switch (qtKey) {
    case Qt::Key_Insert:
    case Qt::Key_Delete:
    case Qt::Key_Home:
    case Qt::Key_End:
    case Qt::Key_PageUp:
    case Qt::Key_PageDown:
    case Qt::Key_Left:
    case Qt::Key_Up:
    case Qt::Key_Right:
    case Qt::Key_Down:
    case Qt::Key_Print:
        return true;

    // 媒体 / 音量 / 浏览器 / 启动 / 菜单键在 Win32 里都是 E0 前缀的扩展键。
    case Qt::Key_MediaNext:
    case Qt::Key_MediaPrevious:
    case Qt::Key_MediaStop:
    case Qt::Key_MediaTogglePlayPause:
    case Qt::Key_MediaPlay:
    case Qt::Key_MediaPause:
    case Qt::Key_VolumeMute:
    case Qt::Key_VolumeDown:
    case Qt::Key_VolumeUp:
    case Qt::Key_LaunchMail:
    case Qt::Key_LaunchMedia:
    case Qt::Key_Back:
    case Qt::Key_Forward:
    case Qt::Key_Refresh:
    case Qt::Key_Stop:
    case Qt::Key_Search:
    case Qt::Key_Favorites:
    case Qt::Key_Menu:
        return true;
    default:
        return false;
    }
}

KeyMapping mapKeyEvent(int qtKey, Qt::KeyboardModifiers mods, quint32 nativeScanCode)
{
    // 右侧修饰键的扫描码带 0xE0 前缀（Qt 在 nativeScanCode() 里已经置好）。
    // ⚠️ 不能用 nativeVirtualKey() 判左右：真键盘左右 Ctrl 都是 0x0011。
    const bool rightSide = (nativeScanCode & 0xE000u) != 0u;

    KeyMapping map;
    switch (qtKey) {
    case Qt::Key_Control:
        // 裸发 0x11 会落到左 Ctrl；置扩展位才是右 Ctrl（实测 VK_RCONTROL 到位）
        map.vk       = 0x11;
        map.extended = rightSide;
        return map;

    case Qt::Key_Alt:
    case Qt::Key_AltGr:   // 部分布局把右 Alt 报成 Key_AltGr：按右 Alt 走，别丢弃
        map.vk       = 0x12;
        map.extended = (qtKey == Qt::Key_AltGr) || rightSide;
        return map;

    case Qt::Key_Meta:
        // ⚠️ 左右 Win 都是扩展键（扫描码 E0 5B / E0 5C）—— 不能按 0xE0 前缀判左右：
        // 真机左 Win 的 nativeScanCode 也带 0xE000，会被误判成右 Win 发成 VK_RWIN
        //（2026-12-25 真机冒烟日志 `vk=0x5c ext=1` 撞到）。看扫描码低字节：0x5C 才是右 Win。
        // 「VK_LWIN + 扩展位」实测仍是左 Win ⇒ 右 Win 只能换码。
        map.vk       = ((nativeScanCode & 0xFFu) == 0x5Cu) ? 0x5C : 0x5B;
        map.extended = (map.vk == 0x5C);
        return map;

    case Qt::Key_Shift:
        // 右 Shift 不是扩展键（扫描码 0x36、无 0xE0 前缀），加扩展位也没用，
        // 必须换成 VK_RSHIFT 才落得到右边。
        map.vk       = (nativeScanCode == 0x36u) ? 0xA1 : 0x10;
        map.extended = false;
        return map;

    default:
        break;
    }

    map.vk       = qtKeyToVirtualKey(qtKey, mods);
    map.extended = qtKeyIsExtended(qtKey, mods);
    return map;
}

} // namespace lanrdp
